package main

// 思考参数的**端到端**判据（2026-11-21）。
//
// 为什么单开一条：`TestApplyThinkingParams` 只盯 `applyThinkingParams` 这个纯函数
// —— 它知道「给定 style/effort 该往 body 里写什么」，但**不知道**这份 body 会不会
// 真的被发出去、途中会不会被谁覆盖。而这条链最容易漏的恰好是装配处：
//
//	① 配置文件字段 → ② `--thinking-style=` 装配（三处 coreArgs 拼接）
//	→ ③ core 解析 flag → ④ `handleModelSwitch` 覆盖 → ⑤ 写请求体
//	→ ⑥ 真发出去 → ⑦ ack 回显
//
// 本用例一次覆盖 ④⑤⑥⑦，并且**两个方向**都判：默认态与清零态是「不得出现」的
// 负对照（否则「无脑总写某个键」的实现也能绿）。②③ 归 `--settings-probe` 的
// live 臂（`gui/src/ProbeSettings.cpp` 填字段 + `tools/regress.py` 读 core 日志）。
//
// 顺带：`t:"model"` 在此之前**没有任何** Go 侧 wire 测试，I11 的运行时行为一直
// 只靠 `validate.py` 对夹具做静态检查。

import (
	"encoding/json"
	"fmt"
	"strings"
	"testing"
	"time"
)

func TestThinkingParams_ReachRequestBody(t *testing.T) {
	ws := t.TempDir()
	var recorded [][]byte
	// 三轮各一条纯文本响应（无 tool_calls）⇒ 每轮恰好一个请求体，下标可直接对应。
	scripts := []sseScript{
		{chunks: []string{deltaChunk("answer-1", "", "")}},
		{chunks: []string{deltaChunk("answer-2", "", "")}},
		{chunks: []string{deltaChunk("answer-3", "", "")}},
	}
	srv := newScriptedServer(t, "test-key-123", scripts, &recorded)

	// ProviderID 非空 ⇒ `newSession` 把它注册进提供商表；没有这一条，
	// `handleModelSwitch` 会以「未知提供商」拒绝，测不到思考参数这条路。
	s, col, lines, stc := newTestSessionCfg(t, llmConfig{
		BaseURL:    srv.URL,
		Model:      "test-model",
		Key:        "test-key-123",
		ProviderID: "test-prov",
	}, "", ws)
	done := runSession(s)

	sendLine(lines, stc, `{"t":"hello","seq":0,"protocol":6,"gui":"test"}`)
	waitFor(t, col, "hello", func(m map[string]any) bool { return m["t"] == "hello" })

	// waitAfter：只从 `from` 之后的行里找。**不能用 `waitFor`**——它扫全量，
	//   第二轮会把第一轮已经收到的 `state idle` 当成本轮的（collector 从头累积），
	//   于是每一轮的等待都立刻"成功"，判据退化成只看第一条。
	waitAfter := func(desc string, from int, cond func(map[string]any) bool) map[string]any {
		t.Helper()
		deadline := time.Now().Add(3 * time.Second)
		for time.Now().Before(deadline) {
			all := col.all()
			start := from
			if start > len(all) {
				start = len(all)
			}
			for _, l := range all[start:] {
				var m map[string]any
				if json.Unmarshal([]byte(l), &m) != nil {
					continue
				}
				if cond(m) {
					return m
				}
			}
			time.Sleep(5 * time.Millisecond)
		}
		t.Fatalf("等待 %s 超时；已收 %d 行：\n%s", desc, col.count(), strings.Join(col.all(), "\n"))
		return nil
	}
	// turn：发一轮 prompt 并等这一轮真的收尾（state 回 idle）。
	turn := func(seq, n int) {
		from := col.count()
		sendLine(lines, stc, fmt.Sprintf(
			`{"t":"prompt","seq":%d,"client_id":"p%d","text":"第%d问"}`, seq, n, n))
		waitAfter("state idle", from, func(m map[string]any) bool {
			return m["t"] == "state" && m["value"] == "idle"
		})
	}
	// switchTo：发 model 请求并等它的确认（按 id 认领，两份请求互不干扰）。
	switchTo := func(id, style, effort string, seq int) map[string]any {
		from := col.count()
		sendLine(lines, stc, fmt.Sprintf(
			`{"t":"model","seq":%d,"id":%q,"provider":"test-prov",`+
				`"thinkingStyle":%q,"thinkingEffort":%q}`, seq, id, style, effort))
		return waitAfter("model ack "+id, from, func(m map[string]any) bool {
			return m["t"] == "model" && m["id"] == id
		})
	}

	// ① 默认态（未配置）跑一轮 —— 负对照。
	turn(1, 1)

	// ② 切到 reasoning_effort/high，确认必须回显**实际采用**的值（I11）。
	ack := switchTo("m1", "reasoning_effort", "high", 2)
	if ack["ok"] != true {
		t.Fatalf("model 切换应成功，确认 = %v", ack)
	}
	if ack["thinkingStyle"] != "reasoning_effort" || ack["thinkingEffort"] != "high" {
		t.Fatalf("确认必须回显已采用的思考参数，got style=%v effort=%v",
			ack["thinkingStyle"], ack["thinkingEffort"])
	}

	// ③ 第三轮请求体必须**真的**带上它（这是本用例的正题）。
	turn(3, 2)

	// ④ 切回「默认」= 空串 ⇒ 清零。确认里这两个字段应当**缺席**（core 只在
	//    非空时回显；「缺席」与「空串」在确认侧同义）。
	ack2 := switchTo("m2", "", "", 4)
	if ack2["ok"] != true {
		t.Fatalf("清空思考参数的切换也应成功，确认 = %v", ack2)
	}
	if _, has := ack2["thinkingStyle"]; has {
		t.Fatalf("空值在确认里必须是**缺席**，got %v", ack2["thinkingStyle"])
	}
	if _, has := ack2["thinkingEffort"]; has {
		t.Fatalf("空值在确认里必须是**缺席**，got %v", ack2["thinkingEffort"])
	}

	turn(5, 3)

	sendLine(lines, stc, `{"t":"bye","seq":6}`)
	<-done

	// ── 断言：请求体（在 session 退出后读，避免和 handler 抢 `recorded`）──
	if len(recorded) != 3 {
		t.Fatalf("三轮应各产生一个请求体，got %d 个", len(recorded))
	}
	bodyOf := func(i int) map[string]any {
		t.Helper()
		var m map[string]any
		if err := json.Unmarshal(recorded[i], &m); err != nil {
			t.Fatalf("第 %d 个请求体不是 JSON：%v\n%s", i+1, err, recorded[i])
		}
		return m
	}
	thinkingKeys := []string{"reasoning_effort", "thinking", "enable_thinking"}

	// ① 负对照：默认态一个思考键都不许出现。
	first := bodyOf(0)
	for _, k := range thinkingKeys {
		if v, has := first[k]; has {
			t.Fatalf("默认态不得发送思考参数 %q（负对照），got %v", k, v)
		}
	}

	// ③ 正题：切过之后必须进请求体，而且值就是用户选的那个。
	second := bodyOf(1)
	if got := second["reasoning_effort"]; got != "high" {
		t.Fatalf("切到 reasoning_effort/high 后请求体必须带 \"reasoning_effort\":\"high\"，got %v", got)
	}
	for _, k := range []string{"thinking", "enable_thinking"} {
		if v, has := second[k]; has {
			t.Fatalf("风格是 reasoning_effort 时不得混写别的风格键 %q，got %v", k, v)
		}
	}

	// ④ 清零之后必须又不出现（否则「切回默认」只是界面上的说法）。
	third := bodyOf(2)
	for _, k := range thinkingKeys {
		if v, has := third[k]; has {
			t.Fatalf("切回默认后仍发送思考参数 %q，got %v（清零失效）", k, v)
		}
	}
}
