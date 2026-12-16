// timers.go —— 一次性会话定时器（协议 v7 `t:"timer"`）。
//
// 设计要点：
//   - 仅在会话内存存活，会话退出 / 冻结时全部取消（不跨重启持久化）；
//   - 仅支持一次性定时器（delay_seconds: 1..86400），到期后通过 fireCh 交由主循环
//     在 idle 态注入 prompt 唤醒 Agent（不打断正在进行的轮次）；
//   - ask 未答期间（I3）不发任何 timer 消息：事件出口统一查 hub.paused，
//     答完由 session 调 resume() 补发；
//   - shutdown() 在 bye / EOF 时取消所有未触发定时器并补发 cancel(session_closed)。
package main

import (
	"fmt"
	"strings"
	"sync"
	"time"
)

const (
	timerMaxActive   = 8
	timerMinDelaySec = 1
	timerMaxDelaySec = 86400
)

type scheduledTimer struct {
	id           string
	call         string
	label        string
	prompt       string
	delaySeconds int
	createdAt    time.Time
	fireAt       time.Time
	status       string // pending / fired / canceled
	reason       string
	t            *time.Timer
}

type timerHub struct {
	mu            sync.Mutex
	timers        map[string]*scheduledTimer
	order         []string
	nextID        int
	active        int
	paused        bool
	closed        bool
	pendingEvents []map[string]any
	sink          func(map[string]any)
	fireCh        chan *scheduledTimer
}

func newTimerHub(sink func(map[string]any)) *timerHub {
	return &timerHub{
		timers: map[string]*scheduledTimer{},
		sink:   sink,
		fireCh: make(chan *scheduledTimer, 32),
	}
}

func (h *timerHub) isControlTool(name string) bool {
	return name == "timer_list" || name == "timer_cancel"
}

func (h *timerHub) setPaused(v bool) {
	h.mu.Lock()
	h.paused = v
	h.mu.Unlock()
}

func (h *timerHub) resume() {
	h.mu.Lock()
	h.paused = false
	queued := h.pendingEvents
	h.pendingEvents = nil
	sink := h.sink
	closed := h.closed
	h.mu.Unlock()
	if closed || sink == nil {
		return
	}
	for _, ev := range queued {
		sink(ev)
	}
}

func (h *timerHub) emitLocked(payload map[string]any) {
	if h.closed || h.sink == nil {
		return
	}
	if h.paused {
		h.pendingEvents = append(h.pendingEvents, payload)
		return
	}
	sink := h.sink
	// Release lock? No: s.emit is thread-safe and non-blocking, and keeping order
	// under h.mu guarantees I18 ordering.
	sink(payload)
}

func (h *timerHub) schedule(delaySec int, prompt, label, callID string) (*scheduledTimer, error) {
	prompt = strings.TrimSpace(prompt)
	if prompt == "" {
		return nil, fmt.Errorf("schedule_timer 缺少非空 prompt 参数")
	}
	if delaySec < timerMinDelaySec || delaySec > timerMaxDelaySec {
		return nil, fmt.Errorf("delay_seconds 必须在 %d..%d 秒之间（收到 %d）",
			timerMinDelaySec, timerMaxDelaySec, delaySec)
	}
	label = strings.TrimSpace(label)
	if label == "" {
		label = clipRunes(firstLine(prompt), 36)
	}

	h.mu.Lock()
	defer h.mu.Unlock()
	if h.closed {
		return nil, fmt.Errorf("会话正在退出，不能再创建定时器")
	}
	if h.active >= timerMaxActive {
		return nil, fmt.Errorf("活跃定时器已达上限（%d）；请先用 timer_cancel 取消不需要的定时器", timerMaxActive)
	}

	h.nextID++
	id := fmt.Sprintf("t%d", h.nextID)
	now := time.Now()
	fireAt := now.Add(time.Duration(delaySec) * time.Second)
	tm := &scheduledTimer{
		id:           id,
		call:         callID,
		label:        label,
		prompt:       prompt,
		delaySeconds: delaySec,
		createdAt:    now,
		fireAt:       fireAt,
		status:       "pending",
	}
	h.timers[id] = tm
	h.order = append(h.order, id)
	h.active++

	ev := map[string]any{
		"t":            "timer",
		"id":           tm.id,
		"phase":        "create",
		"delaySeconds": tm.delaySeconds,
		"fireAt":       tm.fireAt.UTC().Format(time.RFC3339),
		"label":        tm.label,
		"prompt":       tm.prompt,
	}
	if tm.call != "" {
		ev["call"] = tm.call
	}
	h.emitLocked(ev)

	tm.t = time.AfterFunc(time.Duration(delaySec)*time.Second, func() {
		h.onTimerDue(tm)
	})
	return tm, nil
}

func (h *timerHub) onTimerDue(tm *scheduledTimer) {
	h.mu.Lock()
	if h.closed || tm.status != "pending" {
		h.mu.Unlock()
		return
	}
	h.mu.Unlock()
	select {
	case h.fireCh <- tm:
	default:
	}
}

// consumeFire：仅由主循环（session.run）在 idle 态调用，确保状态机与 I18 顺序一致。
func (h *timerHub) consumeFire(id string) (*scheduledTimer, bool) {
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.closed {
		return nil, false
	}
	tm := h.timers[id]
	if tm == nil || tm.status != "pending" {
		return nil, false
	}
	tm.status = "fired"
	h.active--
	h.emitLocked(map[string]any{
		"t":       "timer",
		"id":      tm.id,
		"phase":   "fire",
		"firedAt": time.Now().UTC().Format(time.RFC3339),
	})
	return tm, true
}

func (h *timerHub) cancel(id, reason string) (bool, string) {
	id = strings.TrimSpace(id)
	if id == "" {
		return false, "timer_cancel 缺少 timer_id 参数"
	}
	if reason == "" {
		reason = "tool"
	}
	h.mu.Lock()
	defer h.mu.Unlock()
	tm := h.timers[id]
	if tm == nil {
		return false, fmt.Sprintf("没有这个定时器：%s（用 timer_list 查看）", id)
	}
	if tm.status != "pending" {
		return false, fmt.Sprintf("定时器 %s 已处于 %s 状态，无法取消", id, timerStatusLabel(tm.status))
	}
	if tm.t != nil {
		tm.t.Stop()
	}
	tm.status = "canceled"
	tm.reason = reason
	h.active--
	h.emitLocked(map[string]any{
		"t":      "timer",
		"id":     tm.id,
		"phase":  "cancel",
		"reason": reason,
	})
	return true, fmt.Sprintf("定时器 %s 已取消（%s）。", tm.id, tm.label)
}

func (h *timerHub) shutdown() {
	h.mu.Lock()
	defer h.mu.Unlock()
	if h.closed {
		return
	}
	h.paused = false
	if h.sink != nil {
		for _, ev := range h.pendingEvents {
			h.sink(ev)
		}
	}
	h.pendingEvents = nil
	for _, id := range h.order {
		tm := h.timers[id]
		if tm == nil || tm.status != "pending" {
			continue
		}
		if tm.t != nil {
			tm.t.Stop()
		}
		tm.status = "canceled"
		tm.reason = "session_closed"
		h.active--
		if h.sink != nil {
			h.sink(map[string]any{
				"t":      "timer",
				"id":     tm.id,
				"phase":  "cancel",
				"reason": "session_closed",
			})
		}
	}
	h.closed = true
}

func (h *timerHub) toolSchedule(args map[string]any, callID string) toolResult {
	delay := 0
	switch v := args["delay_seconds"].(type) {
	case float64:
		delay = int(v)
	case int:
		delay = v
	}
	prompt, _ := args["prompt"].(string)
	label, _ := args["label"].(string)
	tm, err := h.schedule(delay, prompt, label, callID)
	if err != nil {
		return toolResult{OK: false, Output: err.Error()}
	}
	return toolResult{
		OK: true,
		Output: fmt.Sprintf("定时器 %s 已创建（%d 秒后触发：%s）。\n到期后将自动唤醒当前会话执行：%s",
			tm.id, tm.delaySeconds, tm.label, tm.prompt),
	}
}

func (h *timerHub) toolList() toolResult {
	h.mu.Lock()
	defer h.mu.Unlock()
	if len(h.order) == 0 {
		return toolResult{OK: true, Output: "（本会话还没有定时器）"}
	}
	var sb strings.Builder
	now := time.Now()
	for _, id := range h.order {
		tm := h.timers[id]
		if tm == nil {
			continue
		}
		extra := ""
		if tm.status == "pending" {
			rem := int(tm.fireAt.Sub(now).Seconds())
			if rem < 0 {
				rem = 0
			}
			extra = fmt.Sprintf("剩余 %ds", rem)
		} else {
			extra = fmt.Sprintf("原定 %ds", tm.delaySeconds)
		}
		fmt.Fprintf(&sb, "%s  %s  %s  %s\n", tm.id, timerStatusLabel(tm.status), extra, tm.label)
	}
	return toolResult{OK: true, Output: strings.TrimRight(sb.String(), "\n")}
}

func (h *timerHub) toolCancel(args map[string]any) toolResult {
	id, _ := args["timer_id"].(string)
	ok, msg := h.cancel(id, "tool")
	return toolResult{OK: ok, Output: msg}
}

func timerStatusLabel(s string) string {
	switch s {
	case "pending":
		return "等待中"
	case "fired":
		return "已触发"
	case "canceled":
		return "已取消"
	}
	return s
}
