package main

import (
	"context"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"
)

func TestLLMRetry_TransientErrorsBackoffSchedule(t *testing.T) {
	var attempts atomic.Int32
	statuses := []int{502, 429, 503, 500, 504}
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		n := int(attempts.Add(1))
		if n <= len(statuses) {
			http.Error(w, fmt.Sprintf("err-%d", n), statuses[n-1])
			return
		}
		w.Header().Set("Content-Type", "text/event-stream")
		fmt.Fprintf(w, "data: %s\n\n", deltaChunk("成功恢复", "", ""))
		fmt.Fprint(w, "data: [DONE]\n\n")
	}))
	t.Cleanup(srv.Close)

	c := newLLMClient(llmConfig{BaseURL: srv.URL, Model: "deepseek-chat", Key: "k"}, t.Logf)
	var delays []time.Duration
	c.retryWait = func(ctx context.Context, d time.Duration) error {
		delays = append(delays, d)
		return nil
	}

	var got strings.Builder
	_, _, err := c.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil,
		func(content, reasoning string) { got.WriteString(content) }, nil)
	if err != nil {
		t.Fatalf("预期第 6 次成功，却失败: %v", err)
	}
	if got.String() != "成功恢复" {
		t.Fatalf("内容不符: got %q", got.String())
	}
	if int(attempts.Load()) != 6 {
		t.Fatalf("请求次数 = %d，期望 6", attempts.Load())
	}
	wantDelays := []time.Duration{1 * time.Second, 2 * time.Second, 4 * time.Second, 8 * time.Second, 16 * time.Second}
	if len(delays) != len(wantDelays) {
		t.Fatalf("退避次数 = %d，期望 %d (%v)", len(delays), len(wantDelays), delays)
	}
	for i, w := range wantDelays {
		if delays[i] != w {
			t.Errorf("第 %d 次退避 = %v，期望 %v", i+1, delays[i], w)
		}
	}

	// 验证 maxRetries=7 时第 6、7 次退避封顶在 24s
	attempts.Store(0)
	var attemptsCap atomic.Int32
	srvCap := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		n := int(attemptsCap.Add(1))
		if n <= 7 {
			http.Error(w, "busy", http.StatusServiceUnavailable)
			return
		}
		w.Header().Set("Content-Type", "text/event-stream")
		fmt.Fprintf(w, "data: %s\n\n", deltaChunk("ok", "", ""))
		fmt.Fprint(w, "data: [DONE]\n\n")
	}))
	t.Cleanup(srvCap.Close)
	cCap := newLLMClient(llmConfig{BaseURL: srvCap.URL, Model: "deepseek-chat", Key: "k"}, t.Logf)
	cCap.maxRetries = 7
	var delaysCap []time.Duration
	cCap.retryWait = func(ctx context.Context, d time.Duration) error {
		delaysCap = append(delaysCap, d)
		return nil
	}
	if _, _, err := cCap.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil, nil, nil); err != nil {
		t.Fatalf("cap 测试失败: %v", err)
	}
	wantCap := []time.Duration{
		1 * time.Second, 2 * time.Second, 4 * time.Second,
		8 * time.Second, 16 * time.Second, 24 * time.Second, 24 * time.Second,
	}
	if len(delaysCap) != len(wantCap) {
		t.Fatalf("cap 退避次数 = %d，期望 %d", len(delaysCap), len(wantCap))
	}
	for i, w := range wantCap {
		if delaysCap[i] != w {
			t.Errorf("cap 第 %d 次退避 = %v，期望 %v", i+1, delaysCap[i], w)
		}
	}

	// 验证 Retry-After 覆盖较小退避并封顶 30s
	var raAttempts atomic.Int32
	srvRA := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		n := int(raAttempts.Add(1))
		if n == 1 {
			w.Header().Set("Retry-After", "5")
			http.Error(w, "rate limit", http.StatusTooManyRequests)
			return
		}
		if n == 2 {
			w.Header().Set("Retry-After", "120")
			http.Error(w, "rate limit", http.StatusTooManyRequests)
			return
		}
		w.Header().Set("Content-Type", "text/event-stream")
		fmt.Fprintf(w, "data: %s\n\n", deltaChunk("ra-ok", "", ""))
		fmt.Fprint(w, "data: [DONE]\n\n")
	}))
	t.Cleanup(srvRA.Close)
	cRA := newLLMClient(llmConfig{BaseURL: srvRA.URL, Model: "deepseek-chat", Key: "k"}, t.Logf)
	var delaysRA []time.Duration
	cRA.retryWait = func(ctx context.Context, d time.Duration) error {
		delaysRA = append(delaysRA, d)
		return nil
	}
	if _, _, err := cRA.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil, nil, nil); err != nil {
		t.Fatalf("Retry-After 测试失败: %v", err)
	}
	if len(delaysRA) != 2 || delaysRA[0] != 5*time.Second || delaysRA[1] != 30*time.Second {
		t.Fatalf("Retry-After 退避 = %v，期望 [5s 30s]", delaysRA)
	}
}

func TestLLMRetry_ExhaustedAfterMaxRetries(t *testing.T) {
	var attempts atomic.Int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		attempts.Add(1)
		http.Error(w, "always down", http.StatusServiceUnavailable)
	}))
	t.Cleanup(srv.Close)

	c := newLLMClient(llmConfig{BaseURL: srv.URL, Model: "deepseek-chat", Key: "k"}, t.Logf)
	c.retryWait = func(ctx context.Context, d time.Duration) error { return nil }

	_, _, err := c.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil, nil, nil)
	if err == nil {
		t.Fatal("期望重试耗尽后返回错误")
	}
	if int(attempts.Load()) != 6 {
		t.Fatalf("请求次数 = %d，期望 6（1 次初始 + 5 次重试）", attempts.Load())
	}
	if !strings.Contains(err.Error(), "已重试 5 次仍失败") {
		t.Fatalf("错误信息应包含重试次数: %v", err)
	}
}

func TestLLMRetry_NonRetryableFailsImmediately(t *testing.T) {
	for _, code := range []int{400, 401, 403, 404} {
		t.Run(fmt.Sprintf("HTTP_%d", code), func(t *testing.T) {
			var attempts atomic.Int32
			srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
				attempts.Add(1)
				http.Error(w, "client error", code)
			}))
			t.Cleanup(srv.Close)

			c := newLLMClient(llmConfig{BaseURL: srv.URL, Model: "deepseek-chat", Key: "k"}, t.Logf)
			retryCalled := 0
			c.retryWait = func(ctx context.Context, d time.Duration) error { return nil }

			_, _, err := c.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil, nil,
				func(ev llmRetryEvent) { retryCalled++ })
			if err == nil {
				t.Fatalf("HTTP %d 应返回错误", code)
			}
			if int(attempts.Load()) != 1 || retryCalled != 0 {
				t.Fatalf("HTTP %d 不应重试: attempts=%d retryCalled=%d", code, attempts.Load(), retryCalled)
			}
		})
	}
}

func TestLLMRetry_MidStreamDisconnectDiscardsAndResends(t *testing.T) {
	var attempts atomic.Int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		n := attempts.Add(1)
		if n == 1 {
			hj, ok := w.(http.Hijacker)
			if !ok {
				t.Fatal("ResponseWriter 不支持 Hijack")
			}
			conn, buf, err := hj.Hijack()
			if err != nil {
				t.Fatalf("Hijack 失败: %v", err)
			}
			// 写 chunked HTTP 200 SSE 响应头与半截输出，然后直接关闭 TCP 连接（不发 0\r\n\r\n 终止块）
			_, _ = buf.WriteString("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n")
			chunk1 := fmt.Sprintf("data: %s\n\n", deltaChunk("半句正文", "半句思考", `[{"index":0,"id":"call_bad","function":{"name":"read_file","arguments":"{\"path\":\"broken"}}]`))
			_, _ = fmt.Fprintf(buf, "%x\r\n%s\r\n", len(chunk1), chunk1)
			_ = buf.Flush()
			_ = conn.Close()
			return
		}
		w.Header().Set("Content-Type", "text/event-stream")
		fmt.Fprintf(w, "data: %s\n\n", deltaChunk("完整正文", "完整思考", `[{"index":0,"id":"call_ok","function":{"name":"list_dir","arguments":"{}"}}]`))
		fmt.Fprintf(w, "data: {\"choices\":[],\"usage\":{\"prompt_tokens\":100,\"completion_tokens\":25}}\n\n")
		fmt.Fprint(w, "data: [DONE]\n\n")
	}))
	t.Cleanup(srv.Close)

	c := newLLMClient(llmConfig{BaseURL: srv.URL, Model: "deepseek-chat", Key: "k"}, t.Logf)
	c.retryWait = func(ctx context.Context, d time.Duration) error { return nil }

	var retryEvents []llmRetryEvent
	calls, usage, err := c.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil, nil,
		func(ev llmRetryEvent) { retryEvents = append(retryEvents, ev) })
	if err != nil {
		t.Fatalf("中途断流重连应成功，却报错: %v", err)
	}
	if len(retryEvents) != 1 || !retryEvents[0].HadPartialOut {
		t.Fatalf("预期 1 次带 HadPartialOut=true 的重连事件，got %+v", retryEvents)
	}
	if len(calls) != 1 || calls[0].ID != "call_ok" || calls[0].Name != "list_dir" || calls[0].Arguments != "{}" {
		t.Fatalf("工具调用未隔离第一次残缺片: got %+v", calls)
	}
	if usage == nil || usage.PromptTokens != 100 || usage.CompletionTokens != 25 {
		t.Fatalf("usage 不符: %+v", usage)
	}
}

func TestLLMRetry_StreamIdleTimeoutAndKeepAlive(t *testing.T) {
	// Part A: 流内超时触发重连
	stall := make(chan struct{})
	var stallOnce sync.Once
	releaseStall := func() { stallOnce.Do(func() { close(stall) }) }
	var attempts atomic.Int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		n := attempts.Add(1)
		w.Header().Set("Content-Type", "text/event-stream")
		fl := w.(http.Flusher)
		if n == 1 {
			fmt.Fprintf(w, "data: %s\n\n", deltaChunk("半句", "", ""))
			fl.Flush()
			select {
			case <-stall:
			case <-r.Context().Done():
			}
			return
		}
		fmt.Fprintf(w, "data: %s\n\n", deltaChunk("完整回答", "", ""))
		fmt.Fprint(w, "data: [DONE]\n\n")
	}))
	t.Cleanup(func() { releaseStall(); srv.Close() })

	c := newLLMClient(llmConfig{BaseURL: srv.URL, Model: "deepseek-chat", Key: "k"}, t.Logf)
	c.idleTimeout = 80 * time.Millisecond
	c.retryWait = func(ctx context.Context, d time.Duration) error { return nil }

	var retryErrs []string
	var buf strings.Builder
	_, _, err := c.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil,
		func(content, reasoning string) { buf.WriteString(content) },
		func(ev llmRetryEvent) { retryErrs = append(retryErrs, ev.Err.Error()) })
	if err != nil {
		t.Fatalf("流内超时后重连应成功: %v", err)
	}
	if len(retryErrs) != 1 || !strings.Contains(retryErrs[0], "流内超时") {
		t.Fatalf("预期记录流内超时错误，got %v", retryErrs)
	}

	// Part B: DeepSeek `: keep-alive` 注释心跳可重置流内空闲计时器
	var kaAttempts atomic.Int32
	srvKA := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		kaAttempts.Add(1)
		w.Header().Set("Content-Type", "text/event-stream")
		fl := w.(http.Flusher)
		for i := 0; i < 5; i++ {
			time.Sleep(25 * time.Millisecond)
			fmt.Fprint(w, ": keep-alive\n\n")
			fl.Flush()
		}
		fmt.Fprintf(w, "data: %s\n\n", deltaChunk("收到", "", ""))
		fmt.Fprint(w, "data: [DONE]\n\n")
	}))
	t.Cleanup(srvKA.Close)

	cKA := newLLMClient(llmConfig{BaseURL: srvKA.URL, Model: "deepseek-chat", Key: "k"}, t.Logf)
	cKA.idleTimeout = 80 * time.Millisecond
	retriesKA := 0
	var outKA strings.Builder
	_, _, err = cKA.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil,
		func(content, reasoning string) { outKA.WriteString(content) },
		func(ev llmRetryEvent) { retriesKA++ })
	if err != nil {
		t.Fatalf("带 keep-alive 的长流不应超时: %v", err)
	}
	if retriesKA != 0 || int(kaAttempts.Load()) != 1 || outKA.String() != "收到" {
		t.Fatalf("keep-alive 异常: retries=%d attempts=%d out=%q", retriesKA, kaAttempts.Load(), outKA.String())
	}
}

func TestLLMRetry_CancelDuringBackoffExitsImmediately(t *testing.T) {
	var attempts atomic.Int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		attempts.Add(1)
		http.Error(w, "busy", http.StatusServiceUnavailable)
	}))
	t.Cleanup(srv.Close)

	c := newLLMClient(llmConfig{BaseURL: srv.URL, Model: "deepseek-chat", Key: "k"}, t.Logf)
	ctx, cancel := context.WithCancel(context.Background())
	go func() {
		time.Sleep(30 * time.Millisecond)
		cancel()
	}()

	start := time.Now()
	_, _, err := c.Stream(ctx, []chatMessage{{Role: "user", Content: "hi"}}, nil, nil, nil)
	elapsed := time.Since(start)

	if !errors.Is(err, context.Canceled) {
		t.Fatalf("预期 context.Canceled，got %v", err)
	}
	if elapsed > 300*time.Millisecond {
		t.Fatalf("退避期间 cancel 响应过慢: %v", elapsed)
	}
	if int(attempts.Load()) != 1 {
		t.Fatalf("cancel 后不应再发起第 2 次请求: attempts=%d", attempts.Load())
	}
}

func TestLoopE2E_MidStreamRetryDiscardsPartialBlockAndPreservesHistory(t *testing.T) {
	var attempts atomic.Int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		n := attempts.Add(1)
		if n == 1 {
			hj, ok := w.(http.Hijacker)
			if !ok {
				t.Fatal("ResponseWriter 不支持 Hijack")
			}
			conn, buf, err := hj.Hijack()
			if err != nil {
				t.Fatalf("Hijack 失败: %v", err)
			}
			_, _ = buf.WriteString("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n")
			p1 := fmt.Sprintf("data: %s\n\n", deltaChunk("", "残缺思考", ""))
			p2 := fmt.Sprintf("data: %s\n\n", deltaChunk("残缺正文", "", ""))
			_, _ = fmt.Fprintf(buf, "%x\r\n%s\r\n", len(p1), p1)
			_, _ = fmt.Fprintf(buf, "%x\r\n%s\r\n", len(p2), p2)
			_ = buf.Flush()
			_ = conn.Close()
			return
		}
		w.Header().Set("Content-Type", "text/event-stream")
		fmt.Fprintf(w, "data: %s\n\n", deltaChunk("", "完整思考", ""))
		fmt.Fprintf(w, "data: %s\n\n", deltaChunk("完整正文", "", ""))
		fmt.Fprint(w, "data: [DONE]\n\n")
	}))
	t.Cleanup(srv.Close)

	s, col, lines, stc := newTestSession(t, srv.URL, "", "")
	s.llm.(*llmClient).retryWait = func(ctx context.Context, d time.Duration) error { return nil }
	done := runSession(s)

	sendLine(lines, stc, `{"t":"hello","seq":0,"protocol":6,"gui":"test"}`)
	waitFor(t, col, "hello", func(m map[string]any) bool { return m["t"] == "hello" })
	sendLine(lines, stc, `{"t":"prompt","seq":1,"client_id":"p1","text":"你好"}`)
	waitFor(t, col, "state idle", func(m map[string]any) bool { return m["t"] == "state" && m["value"] == "idle" })

	sendLine(lines, stc, `{"t":"bye","seq":2}`)
	<-done

	msgs := parseAll(t, col)
	assertSeqContinuous(t, msgs)
	assertBlockPairs(t, msgs)

	// 检查残缺 assistant 块以 ok:false 收尾，新 assistant 块以 ok:true 收尾，且有可见重连 system 提示
	var partialAsstID, cleanAsstID string
	var sawRetryNotice bool
	blockText := map[string]strings.Builder{}
	blockEndOK := map[string]bool{}
	for _, m := range msgs {
		switch m["t"] {
		case "block_start":
			id, _ := m["id"].(string)
			kind, _ := m["kind"].(string)
			if txt, ok := m["text"].(string); ok {
				b := blockText[id]
				b.WriteString(txt)
				blockText[id] = b
				if kind == "system" && strings.Contains(txt, "重连") {
					sawRetryNotice = true
				}
			}
		case "delta":
			id, _ := m["id"].(string)
			txt, _ := m["text"].(string)
			b := blockText[id]
			b.WriteString(txt)
			blockText[id] = b
		case "block_end":
			id, _ := m["id"].(string)
			ok, _ := m["ok"].(bool)
			blockEndOK[id] = ok
		}
	}
	for id, b := range blockText {
		if b.String() == "残缺正文" {
			partialAsstID = id
		}
		if b.String() == "完整正文" {
			cleanAsstID = id
		}
	}
	if !sawRetryNotice {
		t.Fatal("缺少可见的重连 system 提示")
	}
	if partialAsstID == "" || blockEndOK[partialAsstID] {
		t.Fatalf("残缺 assistant 块应以 ok:false 结束，id=%q ok=%v", partialAsstID, blockEndOK[partialAsstID])
	}
	if cleanAsstID == "" || !blockEndOK[cleanAsstID] {
		t.Fatalf("重连后的 assistant 块应以 ok:true 结束，id=%q ok=%v", cleanAsstID, blockEndOK[cleanAsstID])
	}
	// s.history 只保留完整正文，不能混入残缺正文
	var lastAsst string
	for _, h := range s.history {
		if h.Role == "assistant" {
			lastAsst = h.Content
		}
	}
	if lastAsst != "完整正文" {
		t.Fatalf("历史中的 assistant 正文被污染: got %q", lastAsst)
	}
}

func TestSubagent_MidStreamRetryDiscardsPartialBlock(t *testing.T) {
	ws := t.TempDir()
	var rootIdx, childIdx atomic.Int32
	var recorded [][]byte
	var recMu sync.Mutex

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		raw, _ := io.ReadAll(r.Body)
		isSubagent := strings.Contains(string(raw), childSysMarker)
		if isSubagent {
			cn := childIdx.Add(1)
			if cn == 1 {
				hj, ok := w.(http.Hijacker)
				if !ok {
					t.Fatal("ResponseWriter 不支持 Hijack")
				}
				conn, bw, err := hj.Hijack()
				if err != nil {
					t.Fatalf("Hijack 失败: %v", err)
				}
				_, _ = bw.WriteString("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n")
				p1 := fmt.Sprintf("data: %s\n\n", deltaChunk("子代理残缺", "", ""))
				_, _ = fmt.Fprintf(bw, "%x\r\n%s\r\n", len(p1), p1)
				_ = bw.Flush()
				_ = conn.Close()
				return
			}
			w.Header().Set("Content-Type", "text/event-stream")
			fmt.Fprintf(w, "data: %s\n\n", deltaChunk("子代理干净结论", "", ""))
			fmt.Fprint(w, "data: [DONE]\n\n")
			return
		}

		recMu.Lock()
		recorded = append(recorded, raw)
		recMu.Unlock()

		rn := rootIdx.Add(1)
		w.Header().Set("Content-Type", "text/event-stream")
		if rn == 1 {
			fmt.Fprintf(w, "data: %s\n\n", deltaChunk("", "", `[{"index":0,"id":"call_task_1","function":{"name":"task","arguments":"{\"name\":\"probe\",\"task\":\"检查项目\"}"}}]`))
			fmt.Fprint(w, "data: [DONE]\n\n")
			return
		}
		fmt.Fprintf(w, "data: %s\n\n", deltaChunk("根代理汇总完成", "", ""))
		fmt.Fprint(w, "data: [DONE]\n\n")
	}))
	t.Cleanup(srv.Close)

	s, col, lines, stc := newTestSessionAgents(t, srv.URL, ws,
		agentOpts{on: true, maxParallel: 2, maxTurns: 3, timeout: 10 * time.Second})
	s.llm.(*llmClient).retryWait = func(ctx context.Context, d time.Duration) error { return nil }
	done := runSession(s)

	sendLine(lines, stc, `{"t":"hello","seq":0,"protocol":6,"gui":"test"}`)
	waitFor(t, col, "hello", func(m map[string]any) bool { return m["t"] == "hello" })
	sendLine(lines, stc, `{"t":"prompt","seq":1,"client_id":"p1","text":"派发探查"}`)

	// task 需要 ask 确认
	ask := waitFor(t, col, "task ask", func(m map[string]any) bool { return m["t"] == "ask" })
	sendLine(lines, stc, fmt.Sprintf(`{"t":"answer","seq":2,"id":%q,"choice":"allow"}`, ask["id"]))
	waitFor(t, col, "state idle", func(m map[string]any) bool { return m["t"] == "state" && m["value"] == "idle" })

	sendLine(lines, stc, `{"t":"bye","seq":3}`)
	<-done

	msgs := parseAll(t, col)
	assertSeqContinuous(t, msgs)
	assertBlockPairs(t, msgs)

	// 验证子代理重连 system 通知带 agent 与 parent（I13）
	var sawSubagentRetryNotice bool
	for _, m := range msgs {
		if m["t"] == "block_start" && m["kind"] == "system" {
			if txt, _ := m["text"].(string); strings.Contains(txt, "重连") {
				agentID, _ := m["agent"].(string)
				parentID, _ := m["parent"].(string)
				if agentID != "" && parentID != "" {
					sawSubagentRetryNotice = true
				}
			}
		}
	}
	if !sawSubagentRetryNotice {
		t.Fatalf("子代理重连 system 通知缺少 agent/parent 归属字段（I13）；全部消息:\n%s", strings.Join(col.all(), "\n"))
	}

	// 验证根代理第 2 次请求拿到的 tool 结果只有 "子代理干净结论"，没有 "子代理残缺"
	recMu.Lock()
	defer recMu.Unlock()
	if len(recorded) < 2 {
		t.Fatalf("根代理请求数 = %d，期望 >=2", len(recorded))
	}
	secondReq := string(recorded[1])
	if !strings.Contains(secondReq, "子代理干净结论") || strings.Contains(secondReq, "子代理残缺") {
		t.Fatalf("根代理收到的子代理结果包含残缺文本: %s", secondReq)
	}
}
