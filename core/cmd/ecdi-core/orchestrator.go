package main

import (
	"fmt"
	"strings"
)

const (
	orchPhasePlan          = "plan"
	orchPhaseExecute       = "execute"
	orchApprovalAuto       = "auto"
	orchApprovalAsk        = "ask"
	orchDefaultMaxHandoffs = 4
)

type orchConfig struct {
	enabled     bool
	approval    string
	maxHandoffs int
	executor    llmConfig
}

type orchestratorState struct {
	enabled      bool
	phase        string
	approval     string
	maxHandoffs  int
	handoffCount int
	plannerCfg   llmConfig
	plannerLLM   llmStreamer
	executorCfg  llmConfig
	executorLLM  llmStreamer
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
	executor := map[string]any{
		"provider": s.orch.executorCfg.ProviderID,
		"model":    s.orch.executorCfg.Model,
	}
	if s.orch.executorCfg.Context > 0 {
		executor["context"] = s.orch.executorCfg.Context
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
	s.emit(ev)
	s.log("orchestrator switched to phase=%s provider=%q model=%q context=%d handoffCount=%d",
		phase, targetCfg.ProviderID, targetCfg.Model, targetCfg.Context, s.orch.handoffCount)
}
