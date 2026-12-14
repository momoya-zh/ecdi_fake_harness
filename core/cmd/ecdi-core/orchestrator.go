package main

import (
	"fmt"
	"strings"

	"ecdi-fake-core/internal/contextlog"
)

const (
	orchPhasePlan          = "plan"
	orchPhaseExecute       = "execute"
	orchApprovalAuto       = "auto"
	orchApprovalAsk        = "ask"
	orchDefaultMaxHandoffs = 4

	autoContinuePrefix            = "[系统续行提示] "
	orchContinuePrefix            = "[编排器续行提示] "
	maxTruncatedContinues         = 3
	maxEmptyResponseRetries       = 2
	orchMaxExecAutoContinues      = 3
	orchMaxExecAutoContinuesTotal = 6
)

// 协议 §3.11「`role`」：model 请求可声明本次切换落在哪个编排角色上。
// 空（老 GUI）= planner，行为与加这个字段之前逐位一致。
const (
	rolePlanner  = "planner"
	roleExecutor = "executor"
)

type orchConfig struct {
	enabled     bool
	approval    string
	maxHandoffs int
	executor    llmConfig
}

type orchestratorState struct {
	enabled                bool
	phase                  string
	approval               string
	maxHandoffs            int
	handoffCount           int
	execAutoContinuesTotal int
	plannerCfg             llmConfig
	plannerLLM             llmStreamer
	executorCfg            llmConfig
	executorLLM            llmStreamer
}

func validOrchApproval(v string) bool {
	return v == orchApprovalAuto || v == orchApprovalAsk
}

func modelTagOf(cfg llmConfig) string {
	return cfg.ProviderID + "\x00" + cfg.APIFormat + "\x00" + cfg.Model
}

// sanitizeHistoryForModel：跨模型共享历史时，清除由其他模型产出的 thinking / signature / redacted_thinking，
// 避免 Anthropic / OpenAI-Responses 端点因签名不归属当前模型而拒收（返回浅拷贝，不改 s.history）。
func sanitizeHistoryForModel(hist []chatMessage, activeTag string) []chatMessage {
	if len(hist) == 0 || activeTag == "" {
		return hist
	}
	var out []chatMessage
	for i, m := range hist {
		if m.Role != "assistant" || m.ModelTag == "" || m.ModelTag == activeTag {
			continue
		}
		if m.ReasoningContent == "" && m.ReasoningSignature == "" && len(m.RedactedThinking) == 0 {
			continue
		}
		if out == nil {
			out = make([]chatMessage, len(hist))
			copy(out, hist)
		}
		out[i].ReasoningContent = ""
		out[i].ReasoningSignature = ""
		out[i].RedactedThinking = nil
	}
	if out == nil {
		return hist
	}
	return out
}

func handoffToExecutorToolDef() toolDef {
	str := func(desc string) map[string]any {
		return map[string]any{"type": "string", "description": desc}
	}
	return toolDef{
		Name: "handoff_to_executor",
		Description: "双模型编排器专用：在规划阶段完成只读调研与方案设计后，将完整实施计划交接给实施模型（Executor）执行。" +
			"纯问答或无需改动工作区的请求不要调用本工具，直接回答用户即可。",
		Parameters: map[string]any{
			"type": "object",
			"properties": map[string]any{
				"title":            str("实施任务标题（简洁一句话）"),
				"plan":             str("完整实施计划正文（明确改动文件、步骤、风险与验证方式）"),
				"require_approval": map[string]any{"type": "boolean", "description": "可选：是否强制先弹方案确认卡再交接（默认按编排器配置）"},
				"recommended_mode": str("可选：若需弹窗确认，建议批准后切换的权限模式：edit（默认）/ ask / auto"),
			},
			"required": []string{"title", "plan"},
		},
	}
}

func requestReplanToolDef() toolDef {
	str := func(desc string) map[string]any {
		return map[string]any{"type": "string", "description": desc}
	}
	return toolDef{
		Name: "request_replan",
		Description: "双模型编排器专用：实施阶段遇到前置假设不成立、连续两次验证失败或需要调整整体方案时，退回给规划模型（Planner）复核与重规划。",
		Parameters: map[string]any{
			"type": "object",
			"properties": map[string]any{
				"reason":    str("需要退回重规划的具体原因"),
				"completed": str("可选：当前已完成的改动与验证情况"),
				"blocker":   str("可选：遇到的具体阻塞、报错或歧义"),
			},
			"required": []string{"reason"},
		},
	}
}

type handoffReq struct {
	Title           string
	Plan            string
	RequireApproval bool
	RecommendedMode string
}

func parseHandoffArgs(args map[string]any) (handoffReq, error) {
	var req handoffReq
	title := strings.TrimSpace(toString(args["title"]))
	if title == "" {
		return req, fmt.Errorf("缺少 title 参数")
	}
	plan := strings.TrimSpace(toString(args["plan"]))
	if plan == "" {
		return req, fmt.Errorf("缺少 plan 参数")
	}
	req.Title = clipRunes(title, proposePlanTitleMax)
	req.Plan = clipRunes(plan, proposePlanBodyMax)
	if b, ok := args["require_approval"].(bool); ok {
		req.RequireApproval = b
	}
	rec := strings.ToLower(strings.TrimSpace(toString(args["recommended_mode"])))
	switch rec {
	case permissionEdit, permissionAsk, permissionAuto:
		req.RecommendedMode = rec
	default:
		req.RecommendedMode = permissionEdit
	}
	if req.RecommendedMode == permissionAuto {
		if ok, _ := autoSandboxReady(); !ok {
			req.RecommendedMode = permissionEdit
		}
	}
	return req, nil
}

type replanReq struct {
	Reason    string
	Completed string
	Blocker   string
}

func parseReplanArgs(args map[string]any) (replanReq, error) {
	var req replanReq
	reason := strings.TrimSpace(toString(args["reason"]))
	if reason == "" {
		return req, fmt.Errorf("缺少 reason 参数")
	}
	req.Reason = clipRunes(reason, 1000)
	req.Completed = clipRunes(strings.TrimSpace(toString(args["completed"])), 2000)
	req.Blocker = clipRunes(strings.TrimSpace(toString(args["blocker"])), 2000)
	return req, nil
}

func (s *session) inOrchestratorPlan() bool {
	return s.orch != nil && s.orch.enabled && s.orch.phase == orchPhasePlan
}

func (s *session) inOrchestratorExecute() bool {
	return s.orch != nil && s.orch.enabled && s.orch.phase == orchPhaseExecute
}

func (s *session) currentOrchPhase() string {
	if s.orch != nil && s.orch.enabled {
		return s.orch.phase
	}
	return ""
}

func (s *session) activeModelTag() string {
	return modelTagOf(s.activeCfg)
}

func (s *session) orchestratorHelloPayload() map[string]any {
	if s.orch == nil || !s.orch.enabled {
		return nil
	}
	planner := map[string]any{
		"provider": s.orch.plannerCfg.ProviderID,
		"model":    s.orch.plannerCfg.Model,
	}
	if s.orch.plannerCfg.Context > 0 {
		planner["context"] = s.orch.plannerCfg.Context
	}
	// ★★ 2026-12（协议 §3.17）：思考参数也回显。双侧强度可以互不相同（甚至
	//   同一模型担任两个角色），GUI 若拿本地配置猜，猜错的那一侧用户永远看不见。
	//   非空才发——缺席 = 不发送思考参数（与 §3.11 ack 同规则）。
	if s.orch.plannerCfg.ThinkingStyle != "" {
		planner["thinkingStyle"] = s.orch.plannerCfg.ThinkingStyle
	}
	if s.orch.plannerCfg.ThinkingEffort != "" {
		planner["thinkingEffort"] = s.orch.plannerCfg.ThinkingEffort
	}
	executor := map[string]any{
		"provider": s.orch.executorCfg.ProviderID,
		"model":    s.orch.executorCfg.Model,
	}
	if s.orch.executorCfg.Context > 0 {
		executor["context"] = s.orch.executorCfg.Context
	}
	if s.orch.executorCfg.ThinkingStyle != "" {
		executor["thinkingStyle"] = s.orch.executorCfg.ThinkingStyle
	}
	if s.orch.executorCfg.ThinkingEffort != "" {
		executor["thinkingEffort"] = s.orch.executorCfg.ThinkingEffort
	}
	return map[string]any{
		"enabled":  true,
		"phase":    s.orch.phase,
		"approval": s.orch.approval,
		"planner":  planner,
		"executor": executor,
	}
}

func (s *session) switchOrchestratorPhase(phase, reason string) {
	if s.orch == nil || !s.orch.enabled {
		return
	}
	var targetCfg llmConfig
	var targetLLM llmStreamer
	if phase == orchPhaseExecute {
		targetCfg = s.orch.executorCfg
		targetLLM = s.orch.executorLLM
	} else {
		phase = orchPhasePlan
		targetCfg = s.orch.plannerCfg
		targetLLM = s.orch.plannerLLM
	}
	s.orch.phase = phase
	s.orch.execAutoContinuesTotal = 0
	s.llm = targetLLM
	s.activeCfg = targetCfg
	s.ctxCapacity = targetCfg.Context
	s.maxOutput = targetCfg.MaxOutput
	s.maskOn = false
	s.maskKeep = maskKeepRecentTools
	s.maskNoticedTurn = 0
	s.toolDefsEstOK = false
	s.invalidateUsageBase()

	ev := map[string]any{
		"t":            "orchestrator",
		"phase":        phase,
		"provider":     targetCfg.ProviderID,
		"model":        targetCfg.Model,
		"context":      targetCfg.Context,
		"maxOutput":    targetCfg.MaxOutput,
		"handoffCount": s.orch.handoffCount,
	}
	if strings.TrimSpace(reason) != "" {
		ev["reason"] = clipRunes(strings.TrimSpace(reason), 160)
	}
	// ★★ 2026-12（协议 §3.17）：回显本阶段激活模型**当前生效**的思考参数。
	//   仅供 GUI 让思考 chip 如实反映当前阶段，**不是**控制指令、也不写回配置。
	if targetCfg.ThinkingStyle != "" {
		ev["thinkingStyle"] = targetCfg.ThinkingStyle
	}
	if targetCfg.ThinkingEffort != "" {
		ev["thinkingEffort"] = targetCfg.ThinkingEffort
	}
	s.emit(ev)
	s.log("orchestrator switched to phase=%s provider=%q model=%q context=%d handoffCount=%d",
		phase, targetCfg.ProviderID, targetCfg.Model, targetCfg.Context, s.orch.handoffCount)
}

func isInternalContinueMsg(content string) bool {
	return strings.HasPrefix(content, autoContinuePrefix) || strings.HasPrefix(content, orchContinuePrefix)
}

func isSuccessfulHandoffOutput(content string) bool {
	return strings.Contains(content, "[已进入实施阶段（Executor）]") ||
		strings.Contains(content, "已切换为实施模型") ||
		strings.Contains(content, "已将实施计划交接给实施模型")
}

func isSuccessfulReplanOutput(content string) bool {
	return strings.Contains(content, "[已切回规划阶段（Planner）]") ||
		strings.Contains(content, "实施模型已退回规划模型")
}

func inferOrchestratorPhases(hist []chatMessage) ([]string, map[string]string) {
	toolNames := make(map[string]string)
	for _, m := range hist {
		for _, tc := range m.ToolCalls {
			if tc.ID != "" {
				toolNames[tc.ID] = tc.Function.Name
			}
		}
	}
	phases := make([]string, len(hist))
	cur := orchPhasePlan
	for i, m := range hist {
		switch m.Role {
		case "user":
			if !strings.HasPrefix(m.Content, contextlog.SummaryPrefix) && !isInternalContinueMsg(m.Content) {
				cur = orchPhasePlan
			}
			phases[i] = cur
		case "assistant":
			if m.OrchPhase != "" {
				phases[i] = m.OrchPhase
				cur = m.OrchPhase
			} else {
				phases[i] = cur
			}
		case "tool":
			phases[i] = cur
			switch toolNames[m.ToolCallID] {
			case "handoff_to_executor":
				if isSuccessfulHandoffOutput(m.Content) {
					cur = orchPhaseExecute
				}
			case "request_replan":
				if isSuccessfulReplanOutput(m.Content) {
					cur = orchPhasePlan
				}
			}
		default:
			phases[i] = cur
		}
	}
	return phases, toolNames
}

// prepareOrchestratorHistory：为双模型共享历史视图注入阶段归属标签与过时交接标记，
// 防止新回合的 Planner 误认自己为 Executor（返回浅拷贝，不改 s.history）。
func prepareOrchestratorHistory(hist []chatMessage, activePhase, plannerModel, executorModel string) []chatMessage {
	if len(hist) == 0 || activePhase == "" {
		return hist
	}
	phases, toolNames := inferOrchestratorPhases(hist)

	lastTransitionIdx := -1
	hasPriorExec := false
	lastExecIdx := -1
	hasSummary := false
	summaryIdx := -1
	lastRealUserIdx := -1

	for i, m := range hist {
		switch m.Role {
		case "user":
			if strings.HasPrefix(m.Content, contextlog.SummaryPrefix) {
				hasSummary = true
				summaryIdx = i
			} else if !isInternalContinueMsg(m.Content) {
				lastRealUserIdx = i
			}
		case "assistant":
			if phases[i] == orchPhaseExecute {
				hasPriorExec = true
				lastExecIdx = i
			}
		case "tool":
			name := toolNames[m.ToolCallID]
			if (name == "handoff_to_executor" && isSuccessfulHandoffOutput(m.Content)) ||
				(name == "request_replan" && isSuccessfulReplanOutput(m.Content)) {
				lastTransitionIdx = i
			}
		}
	}

	out := make([]chatMessage, len(hist))
	copy(out, hist)

	for i, m := range out {
		switch m.Role {
		case "assistant":
			if phases[i] != activePhase {
				if activePhase == orchPhasePlan {
					if strings.TrimSpace(m.Content) != "" {
						out[i].Content = "[实施模型 Executor 历史记录]\n" + m.Content
					} else {
						out[i].Content = "[实施模型 Executor 历史操作]"
					}
				} else if activePhase == orchPhaseExecute {
					if strings.TrimSpace(m.Content) != "" {
						out[i].Content = "[规划模型 Planner 历史记录]\n" + m.Content
					} else {
						out[i].Content = "[规划模型 Planner 历史操作]"
					}
				}
			}
		case "tool":
			name := toolNames[m.ToolCallID]
			if name == "handoff_to_executor" && isSuccessfulHandoffOutput(m.Content) {
				if activePhase != orchPhaseExecute || i != lastTransitionIdx {
					out[i].Content = "[历史记录 · 该次阶段交接已结束] " + m.Content
				}
			} else if name == "request_replan" && isSuccessfulReplanOutput(m.Content) {
				if activePhase != orchPhasePlan || i != lastTransitionIdx {
					out[i].Content = "[历史记录 · 该次退回重规划已结束] " + m.Content
				}
			}
		}
	}

	if activePhase == orchPhasePlan && lastRealUserIdx >= 0 &&
		((hasPriorExec && lastRealUserIdx > lastExecIdx) || (hasSummary && lastRealUserIdx > summaryIdx)) {
		anchor := fmt.Sprintf(
			"[编排器阶段提示：当前已切回新回合的「规划阶段（Planner）」，由你（规划模型 %s）以只读权限接管。"+
				"上方带 [实施模型 Executor ...] 标记的消息来自上一阶段的实施模型，并非你当前身份。"+
				"若用户要求继续实施、修复或改动工作区，请先按需用只读工具核查当前工作区实际进度，"+
				"再调用 handoff_to_executor 将剩余/后续步骤交接给实施模型（Executor）执行；"+
				"切勿以实施模型自居或直接尝试写入文件/执行命令。]\n\n",
			plannerModel,
		)
		out[lastRealUserIdx].Content = anchor + out[lastRealUserIdx].Content
	}
	return out
}

func findUnfinishedExecuteTodos(hist []chatMessage) (int, string) {
	toolNames := make(map[string]string)
	for _, m := range hist {
		for _, tc := range m.ToolCalls {
			if tc.ID != "" {
				toolNames[tc.ID] = tc.Function.Name
			}
		}
	}
	startIdx := 0
	for i := len(hist) - 1; i >= 0; i-- {
		m := hist[i]
		if m.Role == "tool" && toolNames[m.ToolCallID] == "handoff_to_executor" && isSuccessfulHandoffOutput(m.Content) {
			startIdx = i + 1
			break
		}
	}
	toolOutputs := make(map[string]string)
	for i := startIdx; i < len(hist); i++ {
		if hist[i].Role == "tool" && hist[i].ToolCallID != "" {
			toolOutputs[hist[i].ToolCallID] = hist[i].Content
		}
	}
	for i := len(hist) - 1; i >= startIdx; i-- {
		m := hist[i]
		if m.Role != "assistant" {
			continue
		}
		for j := len(m.ToolCalls) - 1; j >= 0; j-- {
			tc := m.ToolCalls[j]
			if tc.Function.Name != "todo_write" {
				continue
			}
			if strings.HasPrefix(toolOutputs[tc.ID], "待办清单未更新") {
				continue
			}
			items, err := parseTodos(parseArgs(tc.Function.Arguments))
			if err != nil {
				return 0, ""
			}
			var rem int
			var previews []string
			for _, it := range items {
				if it.Status == todoPending || it.Status == todoInProgress {
					rem++
					if len(previews) < 3 {
						previews = append(previews, it.Content)
					}
				}
			}
			return rem, strings.Join(previews, "；")
		}
	}
	return 0, ""
}

func lastToolBatchHadDenial(hist []chatMessage) bool {
	for i := len(hist) - 1; i >= 0; i-- {
		if hist[i].Role != "tool" {
			break
		}
		if strings.Contains(hist[i].Content, "用户拒绝了该操作。") || strings.Contains(hist[i].Content, "（用户取消") {
			return true
		}
	}
	return false
}

var execMidTaskPausePhrasesCN = []string{
	"接下来我将", "接下来我来", "接下来开始", "接下来继续", "接下来检查", "接下来修改", "接下来运行", "接下来测试", "接下来验证",
	"下面我将", "下面我来", "下面开始", "下面继续",
	"下一步我将", "下一步我来", "下一步开始",
	"现在开始", "现在我将", "现在我来",
	"我将继续", "我会继续", "我先查看", "我先检查", "我先修改", "让我先", "我来先", "准备开始",
	"已收到计划", "收到实施计划", "已交接给实施模型",
	"是否继续", "要不要继续", "需要继续吗", "请确认是否继续", "是否继续执行", "是否执行下一步", "回复继续",
}

var execMidTaskPausePhrasesEN = []string{
	"next, i will", "next i will", "next, i'll", "next i'll",
	"now i will", "now i'll", "i will now", "i'll now",
	"i will continue", "i'll continue",
	"let me now", "let me check", "let me inspect", "let me edit", "let me update", "let me run",
	"should i continue", "shall i continue", "would you like me to continue", "want me to proceed",
}

func looksLikeExecutorMidTaskPause(content string) bool {
	trimmed := strings.TrimSpace(content)
	if trimmed == "" {
		return false
	}
	runes := []rune(trimmed)
	if len(runes) > 240 {
		trimmed = string(runes[len(runes)-240:])
	}
	for _, p := range execMidTaskPausePhrasesCN {
		if strings.Contains(trimmed, p) {
			return true
		}
	}
	lower := strings.ToLower(trimmed)
	for _, p := range execMidTaskPausePhrasesEN {
		if strings.Contains(lower, p) {
			return true
		}
	}
	return false
}
