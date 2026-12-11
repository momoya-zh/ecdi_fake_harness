package main

import (
	"fmt"
	"strings"

	"ecdi-fake-core/internal/wire"
)

const (
	proposePlanTitleMax    = 120
	proposePlanBodyMax     = 20000
	proposePlanFeedbackMax = 2000
)

type proposePlanReq struct {
	Title           string
	Plan            string
	RecommendedMode string
}

func proposePlanToolDef() toolDef {
	str := func(desc string) map[string]any {
		return map[string]any{"type": "string", "description": desc}
	}
	return toolDef{
		Name: "propose_plan",
		Description: "在只读规划模式（plan）下提交完整实施计划并弹出方案确认卡，等待用户一键批准后自动切换为 edit / ask / auto 模式并立即开始实施；" +
			"用户也可退回并附修改意见。仅在 plan 模式下、完成调研与方案设计后调用。",
		Parameters: map[string]any{
			"type": "object",
			"properties": map[string]any{
				"title":            str("方案标题（简洁一句话）"),
				"plan":             str("完整实施计划正文（明确改动文件、步骤、风险与验证方式）"),
				"recommended_mode": str("建议批准后切换的执行模式：edit（默认）/ ask / auto（仅 L1 沙盒就绪时可用）"),
			},
			"required": []string{"title", "plan"},
		},
	}
}

func parseProposePlanArgs(args map[string]any) (proposePlanReq, error) {
	var req proposePlanReq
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

func buildProposePlanOptions(recommended string, autoOK bool) []askUserOption {
	type cand struct {
		mode  string
		key   string
		label string
		desc  string
	}
	all := []cand{
		{permissionEdit, "approve_edit", "批准并切到「写入自动」", "工作区内写文件自动放行，命令仍逐次确认"},
		{permissionAsk, "approve_ask", "批准并切到「需确认」", "每次写入与命令均弹窗确认"},
	}
	if autoOK {
		all = append(all, cand{permissionAuto, "approve_auto", "批准并切到「全自动」", "L1 沙盒内写文件与常规命令自动放行"})
	}
	opts := make([]askUserOption, 0, len(all))
	for _, c := range all {
		if c.mode == recommended {
			opts = append(opts, askUserOption{
				Key:         c.key,
				Label:       c.label + "（推荐）",
				Description: c.desc,
			})
		}
	}
	for _, c := range all {
		if c.mode != recommended {
			opts = append(opts, askUserOption{
				Key:         c.key,
				Label:       c.label,
				Description: c.desc,
			})
		}
	}
	return opts
}

func resolvePlanApprovalMode(choice string) (targetMode string, approved bool) {
	switch strings.TrimSpace(choice) {
	case "approve_edit":
		return permissionEdit, true
	case "approve_ask":
		return permissionAsk, true
	case "approve_auto":
		return permissionAuto, true
	default:
		return "", false
	}
}

func formatProposePlanResult(approved bool, targetMode string, ans wire.GuiMsg) (toolResult, string) {
	feedback := clipRunes(strings.TrimSpace(ans.Text), proposePlanFeedbackMax)
	if approved {
		var sb strings.Builder
		fmt.Fprintf(&sb, "用户已批准实施计划，权限模式已切换为 %s。请立即开始按计划实施。", targetMode)
		if feedback != "" {
			sb.WriteString("\n用户补充说明：")
			sb.WriteString(feedback)
		}
		return toolResult{OK: true, Output: sb.String()}, fmt.Sprintf("已批准 (%s)", targetMode)
	}
	var sb strings.Builder
	sb.WriteString("用户未批准该方案，当前仍处于只读规划模式（plan）。请根据用户意见调整方案。")
	if feedback != "" {
		sb.WriteString("\n修改意见：")
		sb.WriteString(feedback)
	}
	return toolResult{OK: true, Output: sb.String()}, "需修改方案"
}
