package main

import (
	"fmt"
	"strconv"
	"strings"

	"ecdi-fake-core/internal/wire"
)

const (
	askUserMinOptions    = 2
	askUserMaxOptions    = 6
	askUserQuestionMax   = 500
	askUserLabelMax      = 120
	askUserDescMax       = 240
	askUserCustomTextMax = 2000
)

type askUserOption struct {
	Key         string
	Label       string
	Description string
}

type askUserReq struct {
	Question    string
	Options     []askUserOption
	MultiSelect bool
	AllowCustom bool
}

func parseAskUserArgs(args map[string]any) (askUserReq, error) {
	var req askUserReq
	q := strings.TrimSpace(toString(args["question"]))
	if q == "" {
		return req, fmt.Errorf("缺少 question 参数")
	}
	req.Question = clipRunes(q, askUserQuestionMax)

	rawOpts, ok := args["options"]
	if !ok || rawOpts == nil {
		return req, fmt.Errorf("缺少 options 参数（需要 %d–%d 个选项）", askUserMinOptions, askUserMaxOptions)
	}
	arr, ok := rawOpts.([]any)
	if !ok {
		return req, fmt.Errorf("options 必须是数组，收到 %T", rawOpts)
	}
	if len(arr) < askUserMinOptions || len(arr) > askUserMaxOptions {
		return req, fmt.Errorf("options 数量必须在 %d–%d 之间（收到 %d）", askUserMinOptions, askUserMaxOptions, len(arr))
	}

	seenKeys := make(map[string]bool, len(arr))
	opts := make([]askUserOption, 0, len(arr))
	for i, item := range arr {
		var key, label, desc string
		switch v := item.(type) {
		case string:
			label = strings.TrimSpace(v)
		case map[string]any:
			key = strings.TrimSpace(toString(v["key"]))
			label = strings.TrimSpace(toString(v["label"]))
			desc = strings.TrimSpace(toString(v["description"]))
		default:
			return req, fmt.Errorf("第 %d 个选项必须是对象或字符串，收到 %T", i+1, item)
		}
		if label == "" {
			return req, fmt.Errorf("第 %d 个选项缺少 label", i+1)
		}
		if key == "" {
			key = strconv.Itoa(i + 1)
		}
		if seenKeys[key] {
			return req, fmt.Errorf("选项 key 重复：%q", key)
		}
		seenKeys[key] = true
		opts = append(opts, askUserOption{
			Key:         key,
			Label:       clipRunes(label, askUserLabelMax),
			Description: clipRunes(desc, askUserDescMax),
		})
	}
	req.Options = opts

	if ms, ok := args["multi_select"].(bool); ok {
		req.MultiSelect = ms
	}
	req.AllowCustom = true
	if ac, ok := args["allow_custom"].(bool); ok && !ac {
		req.AllowCustom = false
	}
	return req, nil
}

func formatAskUserResult(req askUserReq, ans wire.GuiMsg) (toolResult, string) {
	ch := strings.TrimSpace(ans.Choice)
	if ch == "dismiss" || ch == "cancel" || ch == "deny" {
		return toolResult{
			OK:     true,
			Output: "用户跳过了该澄清问题（未作选择），请基于现有上下文自行判断或直接向用户说明。",
		}, "已跳过"
	}

	optByKey := make(map[string]askUserOption, len(req.Options))
	for _, o := range req.Options {
		optByKey[o.Key] = o
	}

	var keys []string
	if len(ans.Choices) > 0 {
		for _, k := range ans.Choices {
			k = strings.TrimSpace(k)
			if k != "" {
				keys = append(keys, k)
			}
		}
	} else if ch != "" && ch != "custom" && ch != "multi" {
		keys = append(keys, ch)
	}

	customText := clipRunes(strings.TrimSpace(ans.Text), askUserCustomTextMax)

	if len(keys) == 1 && customText == "" {
		k := keys[0]
		if o, ok := optByKey[k]; ok {
			return toolResult{
				OK:     true,
				Output: fmt.Sprintf("用户选择了：[%s] %s", o.Key, o.Label),
			}, "已回答"
		}
		return toolResult{
			OK:     true,
			Output: fmt.Sprintf("用户选择了：%s", k),
		}, "已回答"
	}

	if len(keys) > 0 {
		var sb strings.Builder
		sb.WriteString("用户选择了：\n")
		for _, k := range keys {
			if o, ok := optByKey[k]; ok {
				sb.WriteString(fmt.Sprintf("- [%s] %s\n", o.Key, o.Label))
			} else {
				sb.WriteString(fmt.Sprintf("- %s\n", k))
			}
		}
		if customText != "" {
			sb.WriteString("补充说明：")
			sb.WriteString(customText)
		}
		return toolResult{
			OK:     true,
			Output: strings.TrimRight(sb.String(), "\n"),
		}, "已回答"
	}

	if customText != "" {
		return toolResult{
			OK:     true,
			Output: "用户自定义回答：" + customText,
		}, "已回答"
	}

	return toolResult{
		OK:     true,
		Output: fmt.Sprintf("用户未提供有效选择（原始回复：%s）。", ch),
	}, "已回答"
}
