package main

import (
	"bufio"
	"context"
	"crypto/tls"
	"crypto/x509"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/http/httptest"
	"net/url"
	"runtime"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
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
	_, err := c.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil,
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
	if _, err := cCap.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil, nil, nil); err != nil {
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
	if _, err := cRA.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil, nil, nil); err != nil {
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

	_, err := c.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil, nil, nil)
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

			_, err := c.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil, nil,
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
	res, err := c.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil, nil,
		func(ev llmRetryEvent) { retryEvents = append(retryEvents, ev) })
	if err != nil {
		t.Fatalf("中途断流重连应成功，却报错: %v", err)
	}
	if len(retryEvents) != 1 || !retryEvents[0].HadPartialOut {
		t.Fatalf("预期 1 次带 HadPartialOut=true 的重连事件，got %+v", retryEvents)
	}
	if len(res.Calls) != 1 || res.Calls[0].ID != "call_ok" || res.Calls[0].Name != "list_dir" || res.Calls[0].Arguments != "{}" {
		t.Fatalf("工具调用未隔离第一次残缺片: got %+v", res.Calls)
	}
	if res.Usage == nil || res.Usage.PromptTokens != 100 || res.Usage.CompletionTokens != 25 {
		t.Fatalf("res.Usage 不符: %+v", res.Usage)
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
	_, err := c.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil,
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
	_, err = cKA.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil,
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
	_, err := c.Stream(ctx, []chatMessage{{Role: "user", Content: "hi"}}, nil, nil, nil)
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

func TestLLMRetry_IsRetryableHTTP2Errors(t *testing.T) {
	retryableCases := []error{
		&url.Error{Op: "Post", URL: "https://api.deepseek.com/chat/completions", Err: errors.New("connection error: PROTOCOL_ERROR")},
		&url.Error{Op: "Post", URL: "https://api.deepseek.com/chat/completions", Err: errors.New("stream error: stream ID 1; INTERNAL_ERROR")},
		&url.Error{Op: "Post", URL: "https://api.deepseek.com/chat/completions", Err: errors.New("http2: server sent GOAWAY and closed the connection; LastStreamID=1, ErrCode=NO_ERROR")},
		fmt.Errorf("请求失败: %w", &url.Error{Op: "Post", URL: "https://api.deepseek.com/chat/completions", Err: errors.New("connection error: PROTOCOL_ERROR")}),
		fmt.Errorf("读取流中断: %w", errors.New("stream error: stream ID 3; PROTOCOL_ERROR")),
	}
	for _, err := range retryableCases {
		if !isHTTP2TransportError(err) {
			t.Errorf("isHTTP2TransportError(%v) = false，期望 true", err)
		}
		if ok, _ := isRetryableLLMError(err); !ok {
			t.Errorf("isRetryableLLMError(%v) = false，期望 true", err)
		}
	}

	nonH2Cases := []error{
		context.Canceled,
		context.DeadlineExceeded,
		&llmHTTPError{statusCode: 401, status: "401 Unauthorized", body: "PROTOCOL_ERROR in body"},
		&url.Error{Op: "Post", URL: "https://api.deepseek.com/chat/completions", Err: errors.New("tls: failed to verify certificate")},
		&url.Error{Op: "Post", URL: "https://api.deepseek.com/chat/completions", Err: context.Canceled},
	}
	for _, err := range nonH2Cases {
		if isHTTP2TransportError(err) {
			t.Errorf("isHTTP2TransportError(%v) = true，期望 false", err)
		}
	}
}

func TestLLM_HTTP2ProtocolErrorAutoDowngradeToHTTP1(t *testing.T) {
	// 借 httptest.NewTLSServer 生成本地自签证书后立即关闭，用同一张证书起自定义 TLS 监听器，
	// 精确复现「服务端/杀软代理在 HTTP/2 SETTINGS 帧之前先发 WINDOW_UPDATE → PROTOCOL_ERROR」场景。
	certSrv := httptest.NewTLSServer(http.NotFoundHandler())
	serverCert := certSrv.TLS.Certificates[0]
	caCert := certSrv.Certificate()
	certSrv.Close()

	pool := x509.NewCertPool()
	pool.AddCert(caCert)

	rawLn, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen 失败: %v", err)
	}
	tlsLn := tls.NewListener(rawLn, &tls.Config{
		Certificates: []tls.Certificate{serverCert},
		NextProtos:   []string{"h2", "http/1.1"},
	})
	t.Cleanup(func() { _ = tlsLn.Close() })

	var h2Conns, h1Conns atomic.Int32
	go func() {
		for {
			conn, err := tlsLn.Accept()
			if err != nil {
				return
			}
			go func(c net.Conn) {
				defer c.Close()
				tc := c.(*tls.Conn)
				if err := tc.Handshake(); err != nil {
					return
				}
				if tc.ConnectionState().NegotiatedProtocol == "h2" {
					h2Conns.Add(1)
					// 读客户端 HTTP/2 preface，然后不发 SETTINGS 直接回 WINDOW_UPDATE（精确复现卡巴斯基 HTTPS 扫描 bug）
					preface := make([]byte, 24)
					_, _ = io.ReadFull(tc, preface)
					winUpdate := []byte{
						0x00, 0x00, 0x04, // Length = 4
						0x08,             // Type = WINDOW_UPDATE
						0x00,             // Flags = 0
						0x00, 0x00, 0x00, 0x01, // Stream ID = 1
						0x00, 0x00, 0x1a, 0xe5, // Increment = 6885
					}
					_, _ = tc.Write(winUpdate)
					_, _ = io.Copy(io.Discard, io.LimitReader(tc, 1024))
					return
				}

				h1Conns.Add(1)
				br := bufio.NewReader(tc)
				req, err := http.ReadRequest(br)
				if err != nil {
					return
				}
				_, _ = io.Copy(io.Discard, req.Body)
				_ = req.Body.Close()
				body := fmt.Sprintf("data: %s\n\ndata: [DONE]\n\n", deltaChunk("降级成功", "", ""))
				resp := fmt.Sprintf("HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\nContent-Length: %d\r\n\r\n%s", len(body), body)
				_, _ = io.WriteString(tc, resp)
			}(conn)
		}
	}()

	c := newLLMClient(llmConfig{
		BaseURL: "https://" + rawLn.Addr().String(),
		Model:   "deepseek-chat",
		Key:     " test-key ",
	}, t.Logf)
	c.hc.Transport.(*http.Transport).TLSClientConfig = &tls.Config{RootCAs: pool}
	var waitCalls atomic.Int32
	c.retryWait = func(ctx context.Context, d time.Duration) error {
		waitCalls.Add(1)
		return nil
	}

	// 第 1 次请求：默认走 HTTP/2 撞 PROTOCOL_ERROR 后立即无感降级到 HTTP/1.1 成功
	var out1 strings.Builder
	_, err = c.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil,
		func(content, reasoning string) { out1.WriteString(content) }, nil)
	if err != nil {
		t.Fatalf("第 1 次请求降级 HTTP/1.1 应成功，却报错: %v", err)
	}
	if out1.String() != "降级成功" {
		t.Fatalf("第 1 次响应内容不符: got %q", out1.String())
	}
	if h2Conns.Load() != 1 || h1Conns.Load() != 1 {
		t.Fatalf("第 1 次连接统计异常: h2=%d h1=%d（期望 h2=1, h1=1）", h2Conns.Load(), h1Conns.Load())
	}
	if waitCalls.Load() != 0 {
		t.Fatalf("协议降级应立即重试，不应触发退避等待: waitCalls=%d", waitCalls.Load())
	}

	// 第 2 次请求：已记住降级状态，直接走 HTTP/1.1，不再碰 HTTP/2
	var out2 strings.Builder
	_, err = c.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi again"}}, nil,
		func(content, reasoning string) { out2.WriteString(content) }, nil)
	if err != nil {
		t.Fatalf("第 2 次请求应直接走 HTTP/1.1 成功，却报错: %v", err)
	}
	if out2.String() != "降级成功" {
		t.Fatalf("第 2 次响应内容不符: got %q", out2.String())
	}
	if h2Conns.Load() != 1 || h1Conns.Load() != 2 {
		t.Fatalf("第 2 次连接统计异常: h2=%d h1=%d（期望 h2=1, h1=2）", h2Conns.Load(), h1Conns.Load())
	}
}


func TestLLMRetry_PermanentNetworkErrorsNotRetried(t *testing.T) {
	cases := []struct {
		name string
		err  error
	}{
		{"dns-not-found", &net.DNSError{Err: "no such host", Name: "bad.invalid", IsNotFound: true}},
		{"tls-verify", &tls.CertificateVerificationError{}},
		{"x509-unknown-auth", x509.UnknownAuthorityError{}},
		{"x509-hostname", x509.HostnameError{}},
		{"x509-invalid", x509.CertificateInvalidError{}},
		{"econnrefused", syscall.ECONNREFUSED},
		{"wrapped-url-dns", &url.Error{Op: "Post", URL: "https://bad.invalid", Err: &net.DNSError{IsNotFound: true}}},
	}
	if runtime.GOOS == "windows" {
		cases = append(cases, struct {
			name string
			err  error
		}{"windows-wsaeconnrefused", syscall.Errno(10061)})
	}
	for _, tc := range cases {
		if ok, _ := isRetryableLLMError(tc.err); ok {
			t.Errorf("%s: expected non-retryable, got retryable", tc.name)
		}
	}
}

func TestIdleTimeoutReader_ReuseAndStop(t *testing.T) {
	data := strings.NewReader("line1\nline2\nline3\n")
	r := &idleTimeoutReader{
		rc:      io.NopCloser(data),
		timeout: 200 * time.Millisecond,
	}
	buf := make([]byte, 6)
	for i := 0; i < 3; i++ {
		if _, err := io.ReadFull(r, buf); err != nil {
			t.Fatalf("read %d failed: %v", i, err)
		}
	}
	r.Stop()
	r.mu.Lock()
	timerAfterStop := r.timer
	r.mu.Unlock()
	if timerAfterStop != nil {
		t.Fatalf("expected timer to be nil after Stop()")
	}
}
