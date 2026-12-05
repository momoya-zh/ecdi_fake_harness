package main

// todo.go —— `todo_write`（待办清单，2026-12-05）
//
// 定位：它是**显示用的会话内状态**，不是文件写、不是命令执行。
// 所以它有三条与写/执行工具不同的规矩：
//
//  1. **免 ask**（session.go skipAskReason 的 no-auth 通路）：它不扩大授权面，
//     过门只会让一次多步任务被弹十几次窗。它也不进 `--allow-tools` 默认名单 ——
//     那是「按工具名豁免」的语义，「本来就不需要授权」是另一回事。
//  2. **core 不存副本**：清单的唯一真相是转录里**最后一条合法** `todo_write`
//     的 args。core 里再存一份，切换会话 / 重启 / 回放就会出现两份真相，
//     而双方漂移时没有任何东西能判断谁对。
//  3. **fail-closed**：任何一处不合法都整批拒绝（`ok:false` + 原因），
//     不做「跳过坏项、保留好项」——半份清单比没有清单更误导人。
//
// 协议侧**零改动**：它就是一件普通工具（`block_start.name` + `args` +
// `tool_result`），旧 GUI 会走 `AppTranscript.cpp` 的兜底分支渲染成普通工具行，
// 不崩、不误读。清单卡是 GUI 侧的**显示层**能力，不是契约。

import (
	"fmt"
	"strings"
)

const (
	todoPending    = "pending"
	todoInProgress = "in_progress"
	todoCompleted  = "completed"

	// todoMaxItems：上限。超过就整批拒绝——一份 200 项的清单既读不了，
	// 也说明模型把「待办」当成了「想做的事全列一遍」。
	todoMaxItems = 50
	// todoContentMax：单项正文的码点上限（GUI 每项一行，超长会被裁）。
	todoContentMax = 200
)

type todoItem struct {
	Content string
	Status  string
}

// parseTodos：把 `args.todos` 校验成结构化清单。
//
// ★ `null` 与「字段缺失」都算**错误**，只有显式 `[]` 才是「清空」：
//
//	把 `null` 当成清空会让一次参数拼错的调用静默抹掉用户的清单。
func parseTodos(args map[string]any) ([]todoItem, error) {
	raw, ok := args["todos"]
	if !ok || raw == nil {
		return nil, fmt.Errorf("缺少 todos 参数（必须是数组；清空请显式传 []）")
	}
	arr, ok := raw.([]any)
	if !ok {
		return nil, fmt.Errorf("todos 必须是数组，收到 %T", raw)
	}
	if len(arr) > todoMaxItems {
		return nil, fmt.Errorf("待办项过多（%d 项，上限 %d）", len(arr), todoMaxItems)
	}
	items := make([]todoItem, 0, len(arr))
	for i, v := range arr {
		obj, ok := v.(map[string]any)
		if !ok {
			return nil, fmt.Errorf("第 %d 项必须是对象，收到 %T", i+1, v)
		}
		content := strings.TrimSpace(toString(obj["content"]))
		if content == "" {
			return nil, fmt.Errorf("第 %d 项缺少 content", i+1)
		}
		status := strings.TrimSpace(toString(obj["status"]))
		switch status {
		case todoPending, todoInProgress, todoCompleted:
		default:
			return nil, fmt.Errorf("第 %d 项 status 非法：%q（只认 pending / in_progress / completed）", i+1, status)
		}
		items = append(items, todoItem{Content: clipRunes(content, todoContentMax), Status: status})
	}
	return items, nil
}

// toString：JSON 解码后的值可能不是 string（模型手滑传了数字/布尔）。
// 只认 string，其余回空 —— 由调用方的「非空」判据统一拒绝，不在这里猜。
func toString(v any) string {
	s, _ := v.(string)
	return s
}

// todoSummary：回给模型的 tool_result 正文。
// ★ 写清三类计数（而不是只回「已更新」）：模型靠它判断自己是否漏标了状态。
func todoSummary(items []todoItem) string {
	if len(items) == 0 {
		return "待办清单已清空（0 项）。"
	}
	var done, doing int
	for _, it := range items {
		switch it.Status {
		case todoCompleted:
			done++
		case todoInProgress:
			doing++
		}
	}
	return fmt.Sprintf("待办清单已更新：%d 项（%d 完成 / %d 进行中 / %d 待办）。",
		len(items), done, doing, len(items)-done-doing)
}

// toolTodoWrite：执行入口。零副作用——不碰磁盘、不碰作业表。
func toolTodoWrite(args map[string]any) toolResult {
	items, err := parseTodos(args)
	if err != nil {
		// ★ 整批拒绝，且**不**回显旧清单：tool_result 是给模型看的，
		//   它犯错后需要的是「错在哪」，不是一份与它认知不同的清单。
		return toolResult{OK: false, Output: "待办清单未更新：" + err.Error()}
	}
	return toolResult{OK: true, Output: todoSummary(items)}
}
