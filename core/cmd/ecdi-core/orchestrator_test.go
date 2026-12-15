package main

import (
	"bytes"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"sync/atomic"
	"testing"
	"time"

	"ecdi-fake-core/internal/wire"
)

func newOrchTestSession(t *testing.T, plannerURL, executorURL string, approval string, maxHandoffs int, perm string) (*session, chan wire.StampedLine, *bytes.Buffer) {
	t.Helper()
	ws := t.TempDir()
	lines := make(chan wire.StampedLine, 32)
	var stc atomic.Int32
	stc.Store(wire.CodeIdle)
	var out bytes.Buffer

	plannerCfg := llmConfig{
		Driver:     llmDriverOpenAI,
		APIFormat:  llmAPIFormatOpenAIChat,
		BaseURL:    plannerURL,
		Model:      "planner-v1",
		Key:        "k-plan",
		ProviderID: "prov-plan",
		Context:    200000,
	}
	executorCfg := llmConfig{
		Driver:     llmDriverOpenAI,
		APIFormat:  llmAPIFormatOpenAIChat,
		BaseURL:    executorURL,
		Model:      "exec-v1",
		Key:        "k-exec",
		ProviderID: "prov-exec",
		Context:    1048576,
	}
	s, err := newSessionWithOrch(
		plannerCfg,
		[]string{"read_file", "list_dir", "find_files", "grep", "write_file", "edit_file"},
		nil, "", "s-orch-test", ws, false,
		agentOpts{}, "", 0,
		permConfig{mode: perm},
		orchConfig{enabled: true, approval: approval, maxHandoffs: maxHandoffs, executor: executorCfg},
		lines, &stc, func(string, ...any) {}, &out,
	)
	if err != nil {
		t.Fatalf("newSessionWithOrch: %v", err)
	}
	return s, lines, &out
}

func parseOutEvents(t *testing.T, out *bytes.Buffer) []map[string]any {
	t.Helper()
	var evs []map[string]any
	for _, line := range strings.Split(strings.TrimSpace(out.String()), "\n") {
		if strings.TrimSpace(line) == "" {
			continue
		}
		var m map[string]any
		if err := json.Unmarshal([]byte(line), &m); err != nil {
			t.Fatalf("bad jsonl %q: %v", line, err)
		}
		evs = append(evs, m)
	}
	return evs
}

func sseScriptHandler(t *testing.T, scripts []sseScript, bodies *[]string, mu *sync.Mutex) http.HandlerFunc {
	t.Helper()
	idx := 0
	return func(w http.ResponseWriter, r *http.Request) {
		b, _ := io.ReadAll(r.Body)
		mu.Lock()
		if bodies != nil {
			*bodies = append(*bodies, string(b))
		}
		var sc sseScript
		if idx < len(scripts) {
			sc = scripts[idx]
			idx++
		} else {
			sc = sseScript{chunks: []string{deltaChunk("fallback", "", "")}}
		}
		mu.Unlock()

		w.Header().Set("Content-Type", "text/event-stream")
		for _, ch := range sc.chunks {
			fmt.Fprintf(w, "data: %s\n\n", ch)
		}
		fmt.Fprint(w, "data: [DONE]\n\n")
	}
}

func TestOrchestrator_SimpleQuestionStaysInPlanner(t *testing.T) {
	var mu sync.Mutex
	var execCalls int
	planSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("Hello! No changes needed.", "", "")}},
	}, nil, &mu))
	defer planSrv.Close()
	execSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		mu.Lock()
		execCalls++
		mu.Unlock()
		w.WriteHeader(500)
	}))
	defer execSrv.Close()

	s, lines, out := newOrchTestSession(t, planSrv.URL, execSrv.URL, orchApprovalAuto, 4, permissionEdit)
	lines <- wire.StampedLine{Text: `{"t":"prompt","client_id":"c1","text":"hi"}`, St: wire.CodeIdle}
	close(lines)
	if err := s.run(); err != nil {
		t.Fatalf("run: %v", err)
	}
	if execCalls != 0 {
		t.Fatalf("executor should not be called for simple question, got %d", execCalls)
	}
	for _, ev := range parseOutEvents(t, out) {
		if ev["t"] == "orchestrator" {
			t.Fatalf("unexpected orchestrator switch event: %v", ev)
		}
	}
}

func TestOrchestrator_AutoHandoffAndExecute(t *testing.T) {
	var mu sync.Mutex
	var planBodies, execBodies []string
	planSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"c1","function":{"name":"handoff_to_executor","arguments":"{\"title\":\"Create a.txt\",\"plan\":\"Write ok to a.txt\"}"}}]`)}},
	}, &planBodies, &mu))
	defer planSrv.Close()
	execSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"c2","function":{"name":"write_file","arguments":"{\"path\":\"a.txt\",\"content\":\"ok\"}"}}]`)}},
		{chunks: []string{deltaChunk("Created a.txt.", "", "")}},
	}, &execBodies, &mu))
	defer execSrv.Close()

	s, lines, out := newOrchTestSession(t, planSrv.URL, execSrv.URL, orchApprovalAuto, 4, permissionEdit)
	s.providers["prov-exec"] = s.orch.executorCfg
	done := make(chan error, 1)
	go func() { done <- s.run() }()
	lines <- wire.StampedLine{Text: `{"t":"prompt","client_id":"c1","text":"create a.txt"}`, St: wire.CodeIdle}
	for i := 0; i < 300; i++ {
		if strings.Contains(out.String(), `"value":"idle"`) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	close(lines)
	if err := <-done; err != nil {
		t.Fatalf("run: %v", err)
	}
	got, err := os.ReadFile(filepath.Join(s.cwd, "a.txt"))
	if err != nil || string(got) != "ok" {
		t.Fatalf("a.txt = %q, err=%v", string(got), err)
	}
	evs := parseOutEvents(t, out)
	var sawExecSwitch bool
	for _, ev := range evs {
		if ev["t"] == "orchestrator" && ev["phase"] == "execute" && ev["model"] == "exec-v1" {
			sawExecSwitch = true
		}
	}
	if !sawExecSwitch {
		t.Fatalf("expected orchestrator switch to execute phase")
	}
}

func TestOrchestrator_ApprovalGateRejectThenApprove(t *testing.T) {
	var mu sync.Mutex
	planSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"c1","function":{"name":"handoff_to_executor","arguments":"{\"title\":\"Plan v1\",\"plan\":\"Step 1\"}"}}]`)}},
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"c2","function":{"name":"handoff_to_executor","arguments":"{\"title\":\"Plan v2\",\"plan\":\"Step 1 revised\"}"}}]`)}},
	}, nil, &mu))
	defer planSrv.Close()
	execSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("Executed v2.", "", "")}},
	}, nil, &mu))
	defer execSrv.Close()

	s, lines, out := newOrchTestSession(t, planSrv.URL, execSrv.URL, orchApprovalAsk, 4, permissionEdit)

	done := make(chan error, 1)
	go func() {
		done <- s.run()
	}()
	lines <- wire.StampedLine{Text: `{"t":"prompt","client_id":"c1","text":"do it"}`, St: wire.CodeIdle}

	waitAsk := func(seen int) string {
		for i := 0; i < 200; i++ {
			evs := parseOutEvents(t, out)
			var asks []string
			for _, ev := range evs {
				if ev["t"] == "ask" {
					asks = append(asks, ev["id"].(string))
				}
			}
			if len(asks) > seen {
				return asks[seen]
			}
			time.Sleep(10 * time.Millisecond)
		}
		t.Fatalf("timeout waiting for ask #%d", seen+1)
		return ""
	}
	id1 := waitAsk(0)
	lines <- wire.StampedLine{Text: fmt.Sprintf(`{"t":"answer","id":%q,"choice":"revise","text":"add tests"}`, id1), St: wire.CodeWaiting}
	id2 := waitAsk(1)
	lines <- wire.StampedLine{Text: fmt.Sprintf(`{"t":"answer","id":%q,"choice":"approve_edit"}`, id2), St: wire.CodeWaiting}
	for i := 0; i < 300; i++ {
		if strings.Contains(out.String(), `"value":"idle"`) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	close(lines)
	if err := <-done; err != nil {
		t.Fatalf("run: %v", err)
	}
	var execCount int
	for _, ev := range parseOutEvents(t, out) {
		if ev["t"] == "orchestrator" && ev["phase"] == "execute" {
			execCount++
		}
	}
	if execCount != 1 {
		t.Fatalf("expected 1 execute transition after approval, got %d", execCount)
	}
}

func TestOrchestrator_RequestReplanAndMaxHandoffs(t *testing.T) {
	var mu sync.Mutex
	planSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"p1","function":{"name":"handoff_to_executor","arguments":"{\"title\":\"Try 1\",\"plan\":\"Do A\"}"}}]`)}},
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"p2","function":{"name":"handoff_to_executor","arguments":"{\"title\":\"Try 2\",\"plan\":\"Do B\"}"}}]`)}},
		{chunks: []string{deltaChunk("Reached handoff limit, reporting.", "", "")}},
	}, nil, &mu))
	defer planSrv.Close()
	execSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"e1","function":{"name":"request_replan","arguments":"{\"reason\":\"Blocked on A\"}"}}]`)}},
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"e2","function":{"name":"request_replan","arguments":"{\"reason\":\"Blocked on B\"}"}}]`)}},
		{chunks: []string{deltaChunk("Cannot replan further.", "", "")}},
	}, nil, &mu))
	defer execSrv.Close()

	// maxHandoffs=2: handoff(1) -> replan(2) -> next handoff rejected!
	s, lines, out := newOrchTestSession(t, planSrv.URL, execSrv.URL, orchApprovalAuto, 2, permissionEdit)
	done := make(chan error, 1)
	go func() { done <- s.run() }()
	lines <- wire.StampedLine{Text: `{"t":"prompt","client_id":"c1","text":"complex"}`, St: wire.CodeIdle}
	for i := 0; i < 300; i++ {
		if strings.Contains(out.String(), `"value":"idle"`) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	close(lines)
	if err := <-done; err != nil {
		t.Fatalf("run: %v", err)
	}
	var phases []string
	for _, ev := range parseOutEvents(t, out) {
		if ev["t"] == "orchestrator" {
			phases = append(phases, ev["phase"].(string))
		}
	}
	if strings.Join(phases, ",") != "execute,plan" {
		t.Fatalf("phases = %v, want [execute plan]", phases)
	}
}

func TestOrchestrator_CrossModelThinkingSanitized(t *testing.T) {
	hist := []chatMessage{
		{Role: "user", Content: "hi"},
		{
			Role:               "assistant",
			Content:            "let me check",
			ReasoningContent:   "secret thoughts",
			ReasoningSignature: "sig-claude-123",
			RedactedThinking:   []string{"red-1"},
			ModelTag:           "prov-plan\x00anthropic\x00claude",
		},
		{Role: "user", Content: "next"},
	}
	same := sanitizeHistoryForModel(hist, "prov-plan\x00anthropic\x00claude")
	if same[1].ReasoningSignature != "sig-claude-123" || same[1].ReasoningContent != "secret thoughts" {
		t.Fatalf("same model should keep reasoning fields")
	}
	diff := sanitizeHistoryForModel(hist, "prov-exec\x00openai-chat\x00u2-flash")
	if diff[1].ReasoningSignature != "" || diff[1].ReasoningContent != "" || len(diff[1].RedactedThinking) != 0 {
		t.Fatalf("different model must strip reasoning/signature/redacted fields, got %+v", diff[1])
	}
	// Original slice must remain untouched
	if hist[1].ReasoningSignature != "sig-claude-123" {
		t.Fatalf("original history mutated")
	}
}

func TestOrchestrator_ReadOnlyGuardInPlanPhase(t *testing.T) {
	var mu sync.Mutex
	planSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"p1","function":{"name":"write_file","arguments":"{\"path\":\"x.txt\",\"content\":\"bad\"}"}}]`)}},
		{chunks: []string{deltaChunk("Cannot write in plan phase.", "", "")}},
	}, nil, &mu))
	defer planSrv.Close()
	execSrv := httptest.NewServer(http.NotFoundHandler())
	defer execSrv.Close()

	s, lines, _ := newOrchTestSession(t, planSrv.URL, execSrv.URL, orchApprovalAuto, 4, permissionEdit)
	lines <- wire.StampedLine{Text: `{"t":"prompt","client_id":"c1","text":"write x.txt"}`, St: wire.CodeIdle}
	close(lines)
	if err := s.run(); err != nil {
		t.Fatalf("run: %v", err)
	}
	if _, err := os.Stat(filepath.Join(s.cwd, "x.txt")); !os.IsNotExist(err) {
		t.Fatalf("x.txt must not be created during plan phase")
	}
}

func TestNormalizeToolCallArguments_WireSanitization(t *testing.T) {
	truncated := `{"options":[{"key":"a","label":"unterminated`
	msgs := []chatMessage{
		{Role: "user", Content: "hi"},
		{
			Role: "assistant",
			ToolCalls: []apiToolCall{
				{ID: "c_valid", Type: "function", Function: funcSpec{Name: "read_file", Arguments: `{"path":"a.txt"}`}},
				{ID: "c_empty", Type: "function", Function: funcSpec{Name: "list_dir", Arguments: "  "}},
				{ID: "c_bad", Type: "function", Function: funcSpec{Name: "ask_user", Arguments: truncated}},
				{ID: "c_arr", Type: "function", Function: funcSpec{Name: "grep", Arguments: `[1,2]`}},
			},
		},
	}

	rawChat, err := (openaiChatCodec{}).BuildPayload(llmConfig{Model: "u2-flash"}, msgs, nil)
	if err != nil {
		t.Fatalf("openaiChatCodec.BuildPayload: %v", err)
	}
	if msgs[1].ToolCalls[2].Function.Arguments != truncated {
		t.Fatalf("BuildPayload mutated caller msgs slice")
	}

	var chatBody struct {
		Messages []struct {
			Role      string `json:"role"`
			ToolCalls []struct {
				ID       string `json:"id"`
				Function struct {
					Arguments string `json:"arguments"`
				} `json:"function"`
			} `json:"tool_calls"`
		} `json:"messages"`
	}
	if err := json.Unmarshal(rawChat, &chatBody); err != nil {
		t.Fatalf("unmarshal chat payload: %v", err)
	}
	tcs := chatBody.Messages[1].ToolCalls
	if tcs[0].Function.Arguments != `{"path":"a.txt"}` {
		t.Fatalf("valid arguments changed: %q", tcs[0].Function.Arguments)
	}
	if tcs[1].Function.Arguments != "{}" {
		t.Fatalf("empty arguments want {}, got %q", tcs[1].Function.Arguments)
	}
	for _, idx := range []int{2, 3} {
		var obj map[string]any
		if err := json.Unmarshal([]byte(tcs[idx].Function.Arguments), &obj); err != nil || obj == nil {
			t.Fatalf("chat tc[%d] arguments not valid JSON object: %q (err=%v)", idx, tcs[idx].Function.Arguments, err)
		}
	}

	rawResp, err := (openaiResponsesCodec{}).BuildPayload(llmConfig{Model: "gpt-5"}, msgs, nil)
	if err != nil {
		t.Fatalf("openaiResponsesCodec.BuildPayload: %v", err)
	}
	var respBody struct {
		Input []struct {
			Type      string `json:"type"`
			Arguments string `json:"arguments"`
		} `json:"input"`
	}
	if err := json.Unmarshal(rawResp, &respBody); err != nil {
		t.Fatalf("unmarshal responses payload: %v", err)
	}
	for _, item := range respBody.Input {
		if item.Type != "function_call" {
			continue
		}
		var obj map[string]any
		if err := json.Unmarshal([]byte(item.Arguments), &obj); err != nil || obj == nil {
			t.Fatalf("responses function_call arguments not valid JSON object: %q (err=%v)", item.Arguments, err)
		}
	}
}

func TestOrchestrator_FollowUpTurnPlannerIdentityAndFraming(t *testing.T) {
	var mu sync.Mutex
	var planBodies, execBodies []string
	planSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"p1","function":{"name":"handoff_to_executor","arguments":"{\"title\":\"Create a.txt\",\"plan\":\"Write ok to a.txt\"}"}}]`)}},
		{chunks: []string{deltaChunk("我将先核查现状再交接实施。", "", "")}},
	}, &planBodies, &mu))
	defer planSrv.Close()
	execSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"e1","function":{"name":"write_file","arguments":"{\"path\":\"a.txt\",\"content\":\"ok\"}"}}]`)}},
		{chunks: []string{deltaChunk("已完成 a.txt。", "", "")}},
	}, &execBodies, &mu))
	defer execSrv.Close()

	s, lines, out := newOrchTestSession(t, planSrv.URL, execSrv.URL, orchApprovalAuto, 4, permissionEdit)
	s.providers["prov-exec"] = s.orch.executorCfg
	done := make(chan error, 1)
	go func() { done <- s.run() }()

	lines <- wire.StampedLine{Text: `{"t":"prompt","client_id":"c1","text":"create a.txt"}`, St: wire.CodeIdle}
	for i := 0; i < 300; i++ {
		if strings.Contains(out.String(), `"value":"idle"`) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}

	out.Reset()
	lines <- wire.StampedLine{Text: `{"t":"prompt","client_id":"c2","text":"继续"}`, St: wire.CodeIdle}
	for i := 0; i < 300; i++ {
		if strings.Contains(out.String(), `"value":"idle"`) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	close(lines)
	if err := <-done; err != nil {
		t.Fatalf("run: %v", err)
	}

	mu.Lock()
	defer mu.Unlock()
	if len(planBodies) < 2 {
		t.Fatalf("expected >= 2 planner requests, got %d", len(planBodies))
	}
	turn2Body := planBodies[1]
	if strings.Contains(turn2Body, "write_file / edit_file 自动放行") {
		t.Fatalf("turn 2 planner system prompt leaked edit-mode auto-allow hint")
	}
	if !strings.Contains(turn2Body, "你是规划模型（Planner，只读权限），不是实施模型（Executor）") {
		t.Fatalf("turn 2 planner system prompt missing Planner identity")
	}
	if !strings.Contains(turn2Body, "[实施模型 Executor 历史") {
		t.Fatalf("turn 2 planner history missing Executor attribution tag")
	}
	if !strings.Contains(turn2Body, "[历史记录 · 该次阶段交接已结束]") {
		t.Fatalf("turn 2 planner history missing stale handoff tag")
	}
	if !strings.Contains(turn2Body, "[编排器阶段提示：当前已切回新回合的「规划阶段（Planner）」") {
		t.Fatalf("turn 2 planner user message missing new-turn Planner anchor")
	}
	// Verify s.history itself was not mutated
	for _, m := range s.history {
		if strings.Contains(m.Content, "[实施模型 Executor 历史") || strings.Contains(m.Content, "[历史记录 · 该次阶段交接已结束]") {
			t.Fatalf("s.history must not be mutated by prepareOrchestratorHistory, got %q", m.Content)
		}
	}
}

func TestOrchestrator_ExecutorAutoContinuesOnTruncatedOutput(t *testing.T) {
	var mu sync.Mutex
	planSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"p1","function":{"name":"handoff_to_executor","arguments":"{\"title\":\"Create a.txt\",\"plan\":\"Write ok\"}"}}]`)}},
	}, nil, &mu))
	defer planSrv.Close()
	execSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{
			deltaChunk("开始执行第", "", ""),
			`{"choices":[{"delta":{},"finish_reason":"length"}]}`,
		}},
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"e1","function":{"name":"write_file","arguments":"{\"path\":\"a.txt\",\"content\":\"ok\"}"}}]`)}},
		{chunks: []string{deltaChunk("已完成。", "", "")}},
	}, nil, &mu))
	defer execSrv.Close()

	s, lines, out := newOrchTestSession(t, planSrv.URL, execSrv.URL, orchApprovalAuto, 4, permissionEdit)
	s.providers["prov-exec"] = s.orch.executorCfg
	done := make(chan error, 1)
	go func() { done <- s.run() }()
	lines <- wire.StampedLine{Text: `{"t":"prompt","client_id":"c1","text":"do it"}`, St: wire.CodeIdle}
	for i := 0; i < 300; i++ {
		if strings.Contains(out.String(), `"value":"idle"`) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	close(lines)
	if err := <-done; err != nil {
		t.Fatalf("run: %v", err)
	}
	got, err := os.ReadFile(filepath.Join(s.cwd, "a.txt"))
	if err != nil || string(got) != "ok" {
		t.Fatalf("a.txt = %q, err=%v", string(got), err)
	}
	if !strings.Contains(out.String(), "模型输出达到长度上限，正在自动续行") {
		t.Fatalf("expected truncation auto-continue notice in output")
	}
}

func TestOrchestrator_ExecutorAutoContinuesOnEmptyResponse(t *testing.T) {
	var mu sync.Mutex
	planSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"p1","function":{"name":"handoff_to_executor","arguments":"{\"title\":\"Create b.txt\",\"plan\":\"Write ok\"}"}}]`)}},
	}, nil, &mu))
	defer planSrv.Close()
	execSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "thinking only...", "")}},
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"e1","function":{"name":"write_file","arguments":"{\"path\":\"b.txt\",\"content\":\"ok\"}"}}]`)}},
		{chunks: []string{deltaChunk("已完成 b.txt。", "", "")}},
	}, nil, &mu))
	defer execSrv.Close()

	s, lines, out := newOrchTestSession(t, planSrv.URL, execSrv.URL, orchApprovalAuto, 4, permissionEdit)
	s.providers["prov-exec"] = s.orch.executorCfg
	done := make(chan error, 1)
	go func() { done <- s.run() }()
	lines <- wire.StampedLine{Text: `{"t":"prompt","client_id":"c1","text":"do it"}`, St: wire.CodeIdle}
	for i := 0; i < 300; i++ {
		if strings.Contains(out.String(), `"value":"idle"`) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	close(lines)
	if err := <-done; err != nil {
		t.Fatalf("run: %v", err)
	}
	got, err := os.ReadFile(filepath.Join(s.cwd, "b.txt"))
	if err != nil || string(got) != "ok" {
		t.Fatalf("b.txt = %q, err=%v", string(got), err)
	}
	if !strings.Contains(out.String(), "模型返回空响应，正在自动重试") {
		t.Fatalf("expected empty-response auto-retry notice")
	}
	for _, m := range s.history {
		if m.Role == "user" && strings.Contains(m.Content, "未输出正文") {
			t.Fatalf("empty-response retry must use transientRetryHint without polluting s.history")
		}
	}
}

func TestOrchestrator_ExecutorAutoContinuesOnUnfinishedTodos(t *testing.T) {
	var mu sync.Mutex
	planSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"p1","function":{"name":"handoff_to_executor","arguments":"{\"title\":\"Two steps\",\"plan\":\"1. a.txt\\n2. b.txt\"}"}}]`)}},
	}, nil, &mu))
	defer planSrv.Close()
	execSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"e1","function":{"name":"todo_write","arguments":"{\"todos\":[{\"content\":\"write a\",\"status\":\"completed\"},{\"content\":\"write b\",\"status\":\"pending\"}]}"}}]`)}},
		{chunks: []string{deltaChunk("第一步已记录。", "", "")}},
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"e2","function":{"name":"write_file","arguments":"{\"path\":\"b.txt\",\"content\":\"done\"}"}},{"index":1,"id":"e3","function":{"name":"todo_write","arguments":"{\"todos\":[{\"content\":\"write a\",\"status\":\"completed\"},{\"content\":\"write b\",\"status\":\"completed\"}]}"}}]`)}},
		{chunks: []string{deltaChunk("全部完成。", "", "")}},
	}, nil, &mu))
	defer execSrv.Close()

	s, lines, out := newOrchTestSession(t, planSrv.URL, execSrv.URL, orchApprovalAuto, 4, permissionEdit)
	s.providers["prov-exec"] = s.orch.executorCfg
	done := make(chan error, 1)
	go func() { done <- s.run() }()
	lines <- wire.StampedLine{Text: `{"t":"prompt","client_id":"c1","text":"do both"}`, St: wire.CodeIdle}
	for i := 0; i < 300; i++ {
		if strings.Contains(out.String(), `"value":"idle"`) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	close(lines)
	if err := <-done; err != nil {
		t.Fatalf("run: %v", err)
	}
	got, err := os.ReadFile(filepath.Join(s.cwd, "b.txt"))
	if err != nil || string(got) != "done" {
		t.Fatalf("b.txt = %q, err=%v", string(got), err)
	}
	if !strings.Contains(out.String(), "待办未完成，正在驱动实施模型继续执行") {
		t.Fatalf("expected unfinished todo auto-continue notice")
	}
}

func TestOrchestrator_ExecutorAutoContinuesOnMidTaskPause(t *testing.T) {
	var mu sync.Mutex
	planSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"p1","function":{"name":"handoff_to_executor","arguments":"{\"title\":\"Two files\",\"plan\":\"Write a and b\"}"}}]`)}},
	}, nil, &mu))
	defer planSrv.Close()
	execSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"e1","function":{"name":"write_file","arguments":"{\"path\":\"a.txt\",\"content\":\"1\"}"}}]`)}},
		{chunks: []string{deltaChunk("第一步已完成，接下来我将修改 b.txt。", "", "")}},
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"e2","function":{"name":"write_file","arguments":"{\"path\":\"b.txt\",\"content\":\"2\"}"}}]`)}},
		{chunks: []string{deltaChunk("所有修改与验证均已完成。", "", "")}},
	}, nil, &mu))
	defer execSrv.Close()

	s, lines, out := newOrchTestSession(t, planSrv.URL, execSrv.URL, orchApprovalAuto, 4, permissionEdit)
	s.providers["prov-exec"] = s.orch.executorCfg
	done := make(chan error, 1)
	go func() { done <- s.run() }()
	lines <- wire.StampedLine{Text: `{"t":"prompt","client_id":"c1","text":"do both"}`, St: wire.CodeIdle}
	for i := 0; i < 300; i++ {
		if strings.Contains(out.String(), `"value":"idle"`) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	close(lines)
	if err := <-done; err != nil {
		t.Fatalf("run: %v", err)
	}
	got, err := os.ReadFile(filepath.Join(s.cwd, "b.txt"))
	if err != nil || string(got) != "2" {
		t.Fatalf("b.txt = %q, err=%v", string(got), err)
	}
	if !strings.Contains(out.String(), "检测到实施模型中途停顿") {
		t.Fatalf("expected mid-task pause auto-continue notice")
	}
}

func TestOrchestrator_ExecutorDoesNotNudgeAfterUserDenial(t *testing.T) {
	var mu sync.Mutex
	var execCalls int
	planSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"p1","function":{"name":"handoff_to_executor","arguments":"{\"title\":\"Write a.txt\",\"plan\":\"Write a.txt\"}"}}]`)}},
	}, nil, &mu))
	defer planSrv.Close()
	execSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		mu.Lock()
		execCalls++
		n := execCalls
		mu.Unlock()
		w.Header().Set("Content-Type", "text/event-stream")
		if n == 1 {
			fmt.Fprintf(w, "data: %s\n\n", deltaChunk("", "", `[{"index":0,"id":"e1","function":{"name":"write_file","arguments":"{\"path\":\"a.txt\",\"content\":\"1\"}"}}]`))
		} else {
			fmt.Fprintf(w, "data: %s\n\n", deltaChunk("用户拒绝了写入，是否继续？", "", ""))
		}
		fmt.Fprint(w, "data: [DONE]\n\n")
	}))
	defer execSrv.Close()

	s, lines, out := newOrchTestSession(t, planSrv.URL, execSrv.URL, orchApprovalAuto, 4, permissionAsk)
	s.allowTools = nil
	done := make(chan error, 1)
	go func() { done <- s.run() }()
	lines <- wire.StampedLine{Text: `{"t":"prompt","client_id":"c1","text":"write a.txt"}`, St: wire.CodeIdle}

	var askID string
	for i := 0; i < 200; i++ {
		for _, ev := range parseOutEvents(t, out) {
			if ev["t"] == "ask" {
				askID, _ = ev["id"].(string)
			}
		}
		if askID != "" {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	if askID == "" {
		t.Fatalf("timeout waiting for ask; out=%s", out.String())
	}
	lines <- wire.StampedLine{Text: fmt.Sprintf(`{"t":"answer","id":%q,"choice":"deny"}`, askID), St: wire.CodeWaiting}
	for i := 0; i < 300; i++ {
		if strings.Contains(out.String(), `"value":"idle"`) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	close(lines)
	if err := <-done; err != nil {
		t.Fatalf("run: %v", err)
	}
	mu.Lock()
	calls := execCalls
	mu.Unlock()
	if calls != 2 {
		t.Fatalf("expected 2 executor calls (no auto-nudge after user denial), got %d", calls)
	}
}

func TestOrchestrator_MaskHistoryProtectsLastHandoffPlan(t *testing.T) {
	bigPlan := strings.Repeat("step ", 300)
	bigOut := strings.Repeat("x", 1500)
	hist := []chatMessage{
		{Role: "user", Content: "build it"},
		{Role: "assistant", ToolCalls: []apiToolCall{{
			ID: "h1", Type: "function", Function: funcSpec{
				Name:      "handoff_to_executor",
				Arguments: fmt.Sprintf(`{"title":"T","plan":%q}`, bigPlan),
			},
		}}},
		{Role: "tool", ToolCallID: "h1", Content: "[已进入实施阶段（Executor）]"},
		{Role: "assistant", ToolCalls: []apiToolCall{{
			ID: "r1", Type: "function", Function: funcSpec{Name: "read_file", Arguments: `{"path":"a.go"}`},
		}}},
		{Role: "tool", ToolCallID: "r1", Content: bigOut},
		{Role: "assistant", ToolCalls: []apiToolCall{{
			ID: "r2", Type: "function", Function: funcSpec{Name: "read_file", Arguments: `{"path":"b.go"}`},
		}}},
		{Role: "tool", ToolCallID: "r2", Content: "recent"},
	}
	masked, _ := maskHistory(hist, 1)
	if !strings.Contains(masked[1].ToolCalls[0].Function.Arguments, bigPlan) {
		t.Fatalf("maskHistory folded away last handoff_to_executor plan")
	}
	if !strings.Contains(masked[4].Content, "[历史工具输出已折叠") {
		t.Fatalf("expected older read_file output to be folded")
	}
}

func TestOrchestrator_ResumePhaseInference(t *testing.T) {
	// Simulate --resume: OrchPhase is empty on all messages.
	hist := []chatMessage{
		{Role: "user", Content: "turn 1"},
		{Role: "assistant", ToolCalls: []apiToolCall{{
			ID: "h1", Type: "function", Function: funcSpec{Name: "handoff_to_executor", Arguments: `{"title":"T1","plan":"P1"}`},
		}}},
		{Role: "tool", ToolCallID: "h1", Content: "已将实施计划交接给实施模型（exec-v1）。"},
		{Role: "assistant", Content: "I wrote the file."},
		{Role: "user", Content: "turn 2"},
	}
	out := prepareOrchestratorHistory(hist, orchPhasePlan, "plan-v1", "exec-v1")
	if !strings.HasPrefix(out[3].Content, "[实施模型 Executor 历史记录]") {
		t.Fatalf("expected inferred Executor tag on resumed assistant message, got %q", out[3].Content)
	}
	if !strings.HasPrefix(out[2].Content, "[历史记录 · 该次阶段交接已结束]") {
		t.Fatalf("expected stale handoff tag on resumed tool message, got %q", out[2].Content)
	}
	if !strings.HasPrefix(out[4].Content, "[编排器阶段提示：当前已切回新回合的「规划阶段（Planner）」") {
		t.Fatalf("expected Planner identity anchor on resumed turn 2 user message, got %q", out[4].Content)
	}
}

func TestOrchestrator_HelloAndPhaseEventsEchoThinking(t *testing.T) {
	var mu sync.Mutex
	planSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"p1","function":{"name":"handoff_to_executor","arguments":"{\"title\":\"Do A\",\"plan\":\"Step A\"}"}}]`)}},
		{chunks: []string{deltaChunk("Done replanning.", "", "")}},
	}, nil, &mu))
	defer planSrv.Close()
	execSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"e1","function":{"name":"request_replan","arguments":"{\"reason\":\"Need replan\"}"}}]`)}},
	}, nil, &mu))
	defer execSrv.Close()

	ws := t.TempDir()
	lines := make(chan wire.StampedLine, 32)
	var stc atomic.Int32
	stc.Store(wire.CodeIdle)
	var out bytes.Buffer

	plannerCfg := llmConfig{
		Driver: llmDriverOpenAI, APIFormat: llmAPIFormatOpenAIChat,
		BaseURL: planSrv.URL, Model: "planner-v1", Key: "k-plan", ProviderID: "prov-plan",
		Context: 200000, ThinkingStyle: "thinking", ThinkingEffort: "high",
	}
	executorCfg := llmConfig{
		Driver: llmDriverOpenAI, APIFormat: llmAPIFormatOpenAIChat,
		BaseURL: execSrv.URL, Model: "exec-v1", Key: "k-exec", ProviderID: "prov-exec",
		Context: 1048576, ThinkingStyle: "reasoning_effort", ThinkingEffort: "low",
	}
	s, err := newSessionWithOrch(
		plannerCfg,
		[]string{"read_file"}, nil, "", "s-orch-think", ws, false,
		agentOpts{}, "", 0, permConfig{mode: permissionEdit},
		orchConfig{enabled: true, approval: orchApprovalAuto, maxHandoffs: 4, executor: executorCfg},
		lines, &stc, func(string, ...any) {}, &out,
	)
	if err != nil {
		t.Fatalf("newSessionWithOrch: %v", err)
	}
	done := make(chan error, 1)
	go func() { done <- s.run() }()
	lines <- wire.StampedLine{Text: `{"t":"prompt","client_id":"c1","text":"go"}`, St: wire.CodeIdle}
	for i := 0; i < 300; i++ {
		if strings.Contains(out.String(), `"value":"idle"`) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	close(lines)
	if err := <-done; err != nil {
		t.Fatalf("run: %v", err)
	}

	evs := parseOutEvents(t, &out)
	hello := evs[0]
	orchObj, _ := hello["orchestrator"].(map[string]any)
	plObj, _ := orchObj["planner"].(map[string]any)
	exObj, _ := orchObj["executor"].(map[string]any)
	if plObj["thinkingStyle"] != "thinking" || plObj["thinkingEffort"] != "high" {
		t.Fatalf("hello.orchestrator.planner thinking mismatch: %v", plObj)
	}
	if exObj["thinkingStyle"] != "reasoning_effort" || exObj["thinkingEffort"] != "low" {
		t.Fatalf("hello.orchestrator.executor thinking mismatch: %v", exObj)
	}

	var sawExec, sawPlan bool
	for _, ev := range evs {
		if ev["t"] != "orchestrator" {
			continue
		}
		switch ev["phase"] {
		case "execute":
			if ev["thinkingStyle"] == "reasoning_effort" && ev["thinkingEffort"] == "low" {
				sawExec = true
			}
		case "plan":
			if ev["thinkingStyle"] == "thinking" && ev["thinkingEffort"] == "high" {
				sawPlan = true
			}
		}
	}
	if !sawExec || !sawPlan {
		t.Fatalf("expected execute(low) and plan(high) orchestrator events, got sawExec=%v sawPlan=%v", sawExec, sawPlan)
	}
}

func TestOrchestrator_RoleExecutorModelSwitch(t *testing.T) {
	var mu sync.Mutex
	var execBodies []string
	planSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"p1","function":{"name":"handoff_to_executor","arguments":"{\"title\":\"Write\",\"plan\":\"Write a.txt\"}"}}]`)}},
	}, nil, &mu))
	defer planSrv.Close()
	execSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("Done.", "", "")}},
	}, &execBodies, &mu))
	defer execSrv.Close()

	s, lines, out := newOrchTestSession(t, planSrv.URL, execSrv.URL, orchApprovalAuto, 4, permissionEdit)
	s.providers["prov-exec"] = s.orch.executorCfg
	done := make(chan error, 1)
	go func() { done <- s.run() }()

	// Case 1: switch executor thinking in plan phase -> no orchestrator event, planner untouched
	lines <- wire.StampedLine{
		Text: `{"t":"model","id":"m1","provider":"prov-exec","model":"exec-v1","thinkingStyle":"reasoning_effort","thinkingEffort":"high","role":"executor"}`,
		St:   wire.CodeIdle,
	}
	for i := 0; i < 200; i++ {
		if strings.Contains(out.String(), `"id":"m1"`) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	evs1 := parseOutEvents(t, out)
	var m1Ack map[string]any
	for _, ev := range evs1 {
		if ev["t"] == "model" && ev["id"] == "m1" {
			m1Ack = ev
		}
		if ev["t"] == "orchestrator" {
			t.Fatalf("role:executor switch must not emit orchestrator phase event: %v", ev)
		}
	}
	if m1Ack == nil || m1Ack["ok"] != true || m1Ack["role"] != "executor" || m1Ack["thinkingEffort"] != "high" {
		t.Fatalf("unexpected m1 ack: %v", m1Ack)
	}
	if s.orch.phase != orchPhasePlan || s.orch.plannerCfg.Model != "planner-v1" {
		t.Fatalf("planner state polluted: phase=%s planner=%s", s.orch.phase, s.orch.plannerCfg.Model)
	}

	// Trigger handoff to executor and verify executor request carries reasoning_effort: high
	lines <- wire.StampedLine{Text: `{"t":"prompt","client_id":"c1","text":"go"}`, St: wire.CodeIdle}
	for i := 0; i < 300; i++ {
		if strings.Contains(out.String(), `"value":"idle"`) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	mu.Lock()
	if len(execBodies) == 0 || !strings.Contains(execBodies[0], `"reasoning_effort":"high"`) {
		mu.Unlock()
		t.Fatalf("expected executor request to carry reasoning_effort:high, got %v", execBodies)
	}
	mu.Unlock()

	// Case 2: switch executor in execute phase while idle -> updates activeCfg
	lines <- wire.StampedLine{
		Text: `{"t":"model","id":"m2","provider":"prov-exec","model":"exec-v1","thinkingStyle":"reasoning_effort","thinkingEffort":"low","role":"executor"}`,
		St:   wire.CodeIdle,
	}
	for i := 0; i < 200; i++ {
		if strings.Contains(out.String(), `"id":"m2"`) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	if s.activeCfg.ThinkingEffort != "low" {
		t.Fatalf("expected activeCfg.ThinkingEffort=low in execute phase, got %q", s.activeCfg.ThinkingEffort)
	}

	// Case 4: unknown role -> ok:false
	lines <- wire.StampedLine{
		Text: `{"t":"model","id":"m3","provider":"prov-exec","model":"exec-v1","role":"reviewer"}`,
		St:   wire.CodeIdle,
	}
	for i := 0; i < 200; i++ {
		if strings.Contains(out.String(), `"id":"m3"`) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	var m3Ack map[string]any
	for _, ev := range parseOutEvents(t, out) {
		if ev["t"] == "model" && ev["id"] == "m3" {
			m3Ack = ev
		}
	}
	if m3Ack == nil || m3Ack["ok"] != false {
		t.Fatalf("expected ok:false for unknown role, got %v", m3Ack)
	}

	close(lines)
	if err := <-done; err != nil {
		t.Fatalf("run: %v", err)
	}

	// Case 3: orchestrator disabled -> role:executor rejected
	ws2 := t.TempDir()
	lines2 := make(chan wire.StampedLine, 8)
	var stc2 atomic.Int32
	stc2.Store(wire.CodeIdle)
	var out2 bytes.Buffer
	s2, err := newSession(
		llmConfig{Driver: llmDriverOpenAI, APIFormat: llmAPIFormatOpenAIChat, BaseURL: planSrv.URL, Model: "p", Key: "k", ProviderID: "prov-p"},
		nil, nil, "", "s-no-orch", ws2, false, agentOpts{}, "", 0, permConfig{mode: permissionEdit},
		lines2, &stc2, func(string, ...any) {}, &out2,
	)
	if err != nil {
		t.Fatalf("newSession: %v", err)
	}
	lines2 <- wire.StampedLine{
		Text: `{"t":"model","id":"m4","provider":"prov-p","model":"p","role":"executor"}`,
		St:   wire.CodeIdle,
	}
	close(lines2)
	if err := s2.run(); err != nil {
		t.Fatalf("s2.run: %v", err)
	}
	var m4Ack map[string]any
	for _, ev := range parseOutEvents(t, &out2) {
		if ev["t"] == "model" && ev["id"] == "m4" {
			m4Ack = ev
		}
	}
	if m4Ack == nil || m4Ack["ok"] != false {
		t.Fatalf("expected ok:false when orchestrator disabled, got %v", m4Ack)
	}
}


func TestOrchestrator_RoleExecutorDoesNotPollutePlanPhaseCapacity(t *testing.T) {
	var mu sync.Mutex
	planSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"p1","function":{"name":"handoff_to_executor","arguments":"{\"title\":\"Do\",\"plan\":\"Step\"}"}}]`)}},
	}, nil, &mu))
	defer planSrv.Close()
	execSrv := httptest.NewServer(sseScriptHandler(t, []sseScript{
		{chunks: []string{deltaChunk("Done.", "", "")}},
	}, nil, &mu))
	defer execSrv.Close()

	s, lines, out := newOrchTestSession(t, planSrv.URL, execSrv.URL, orchApprovalAuto, 4, permissionEdit)
	s.ctxCapacity = 200000
	s.maxOutput = 4096
	s.orch.plannerCfg.Context = 200000
	s.orch.plannerCfg.MaxOutput = 4096
	s.providers["prov-exec"] = s.orch.executorCfg

	done := make(chan error, 1)
	go func() { done <- s.run() }()

	lines <- wire.StampedLine{
		Text: `{"t":"model","id":"m1","provider":"prov-exec","model":"exec-v1","context":1000000,"maxOutput":65536,"role":"executor"}`,
		St:   wire.CodeIdle,
	}
	for i := 0; i < 200; i++ {
		if strings.Contains(out.String(), `"id":"m1"`) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	if s.ctxCapacity != 200000 || s.maxOutput != 4096 {
		t.Fatalf("plan phase capacity polluted by executor switch: ctx=%d maxOut=%d", s.ctxCapacity, s.maxOutput)
	}
	if s.orch.executorCfg.Context != 1000000 || s.orch.executorCfg.MaxOutput != 65536 {
		t.Fatalf("executorCfg not updated: ctx=%d maxOut=%d", s.orch.executorCfg.Context, s.orch.executorCfg.MaxOutput)
	}

	lines <- wire.StampedLine{Text: `{"t":"prompt","client_id":"c1","text":"go"}`, St: wire.CodeIdle}
	for i := 0; i < 300; i++ {
		if strings.Contains(out.String(), `"value":"idle"`) {
			break
		}
		time.Sleep(10 * time.Millisecond)
	}
	if s.ctxCapacity != 1000000 || s.maxOutput != 65536 {
		t.Fatalf("expected execute phase to adopt updated executor capacity, got ctx=%d maxOut=%d", s.ctxCapacity, s.maxOutput)
	}

	close(lines)
	if err := <-done; err != nil {
		t.Fatalf("run: %v", err)
	}
}
