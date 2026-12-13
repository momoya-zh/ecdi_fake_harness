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
		nil, "", "s-orch-test", ws, t.TempDir(), false,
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
