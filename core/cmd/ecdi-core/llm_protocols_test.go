package main

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync/atomic"
	"testing"
	"time"
)

func TestNormalizeAPIFormat(t *testing.T) {
	cases := []struct {
		in      string
		want    string
		wantErr bool
	}{
		{"", llmAPIFormatOpenAIChat, false},
		{"  ", llmAPIFormatOpenAIChat, false},
		{"openai-chat", llmAPIFormatOpenAIChat, false},
		{"OpenAI-Chat", llmAPIFormatOpenAIChat, false},
		{"openai-responses", llmAPIFormatOpenAIResponses, false},
		{"OPENAI-RESPONSES", llmAPIFormatOpenAIResponses, false},
		{"anthropic", llmAPIFormatAnthropic, false},
		{"Anthropic", llmAPIFormatAnthropic, false},
		{"gemini", "", true},
		{"responses", "", true},
	}
	for _, tc := range cases {
		got, err := normalizeAPIFormat(tc.in)
		if tc.wantErr {
			if err == nil {
				t.Errorf("normalizeAPIFormat(%q) expected error, got %q", tc.in, got)
			}
			continue
		}
		if err != nil {
			t.Errorf("normalizeAPIFormat(%q) unexpected error: %v", tc.in, err)
			continue
		}
		if got != tc.want {
			t.Errorf("normalizeAPIFormat(%q) = %q, want %q", tc.in, got, tc.want)
		}
	}
}

func TestCodecEndpointURLs(t *testing.T) {
	chat := openaiChatCodec{}
	if got := chat.EndpointURL("https://api.example.com/v1/"); got != "https://api.example.com/v1/chat/completions" {
		t.Errorf("chat url = %q", got)
	}
	if got := chat.EndpointURL("https://api.example.com/v1/chat/completions"); got != "https://api.example.com/v1/chat/completions" {
		t.Errorf("chat full url = %q", got)
	}

	resp := openaiResponsesCodec{}
	if got := resp.EndpointURL("https://api.openai.com/v1/"); got != "https://api.openai.com/v1/responses" {
		t.Errorf("responses url = %q", got)
	}
	if got := resp.EndpointURL("https://api.openai.com/v1/responses"); got != "https://api.openai.com/v1/responses" {
		t.Errorf("responses full url = %q", got)
	}

	anth := anthropicCodec{}
	if got := anth.EndpointURL("https://api.anthropic.com"); got != "https://api.anthropic.com/v1/messages" {
		t.Errorf("anthropic root url = %q", got)
	}
	if got := anth.EndpointURL("https://api.anthropic.com/v1/"); got != "https://api.anthropic.com/v1/messages" {
		t.Errorf("anthropic v1 url = %q", got)
	}
	if got := anth.EndpointURL("https://api.anthropic.com/v1/messages"); got != "https://api.anthropic.com/v1/messages" {
		t.Errorf("anthropic full url = %q", got)
	}
}

func TestOpenAIResponsesCodec_StreamAndPayload(t *testing.T) {
	var gotPath, gotAuth string
	var gotBody map[string]any

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		gotPath = r.URL.Path
		gotAuth = r.Header.Get("Authorization")
		raw, _ := io.ReadAll(r.Body)
		_ = json.Unmarshal(raw, &gotBody)

		w.Header().Set("Content-Type", "text/event-stream")
		fmt.Fprint(w, "event: response.reasoning_summary_text.delta\n")
		fmt.Fprint(w, `data: {"type":"response.reasoning_summary_text.delta","delta":"先检查"}`+"\n\n")
		fmt.Fprint(w, "event: response.output_text.delta\n")
		fmt.Fprint(w, `data: {"type":"response.output_text.delta","delta":"好的，"}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"response.output_text.delta","delta":"我来读文件。"}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"response.output_item.added","output_index":1,"item":{"id":"fc_1","type":"function_call","call_id":"call_resp_1","name":"read_file","arguments":""}}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"response.function_call_arguments.delta","output_index":1,"item_id":"fc_1","delta":"{\"path\":"}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"response.function_call_arguments.delta","output_index":1,"item_id":"fc_1","delta":"\"a.txt\"}"}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"response.completed","response":{"usage":{"input_tokens":120,"output_tokens":35}}}`+"\n\n")
	}))
	t.Cleanup(srv.Close)

	c := newLLMClient(llmConfig{
		APIFormat:      llmAPIFormatOpenAIResponses,
		BaseURL:        srv.URL + "/v1",
		Model:          "gpt-5.2-codex",
		Key:            "sk-resp",
		MaxOutput:      4096,
		ThinkingEffort: "high",
	}, t.Logf)

	msgs := []chatMessage{
		{Role: "system", Content: "sys-rule"},
		{Role: "user", Content: "hi"},
		{Role: "assistant", Content: "calling", ToolCalls: []apiToolCall{{
			ID: "call_prev", Type: "function", Function: funcSpec{Name: "list_dir", Arguments: `{"path":"."}`},
		}}},
		{Role: "tool", ToolCallID: "call_prev", Content: "a.txt\n"},
	}
	tools := []toolDef{{
		Name:        "read_file",
		Description: "read",
		Parameters:  map[string]any{"type": "object", "properties": map[string]any{"path": map[string]any{"type": "string"}}, "required": []string{"path"}},
	}}

	var textBuf, reasonBuf strings.Builder
	res, err := c.Stream(context.Background(), msgs, tools, func(content, reasoning string) {
		textBuf.WriteString(content)
		reasonBuf.WriteString(reasoning)
	}, nil)
	if err != nil {
		t.Fatalf("Stream failed: %v", err)
	}
	if gotPath != "/v1/responses" {
		t.Fatalf("path = %q, want /v1/responses", gotPath)
	}
	if gotAuth != "Bearer sk-resp" {
		t.Fatalf("auth = %q", gotAuth)
	}
	if gotBody["store"] != false || gotBody["instructions"] != "sys-rule" {
		t.Fatalf("unexpected store/instructions: %v", gotBody)
	}
	if gotBody["max_output_tokens"] != float64(4096) {
		t.Fatalf("max_output_tokens = %v", gotBody["max_output_tokens"])
	}
	if textBuf.String() != "好的，我来读文件。" || reasonBuf.String() != "先检查" {
		t.Fatalf("deltas mismatch: text=%q reason=%q", textBuf.String(), reasonBuf.String())
	}
	if len(res.Calls) != 1 || res.Calls[0].ID != "call_resp_1" || res.Calls[0].Name != "read_file" || res.Calls[0].Arguments != `{"path":"a.txt"}` {
		t.Fatalf("calls = %+v", res.Calls)
	}
	if res.Usage == nil || res.Usage.PromptTokens != 120 || res.Usage.CompletionTokens != 35 {
		t.Fatalf("usage = %+v", res.Usage)
	}
}

func TestAnthropicCodec_StreamPayloadAndRetry(t *testing.T) {
	var attempts atomic.Int32
	var gotPath, gotKey, gotVer string
	var gotBody map[string]any

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		gotPath = r.URL.Path
		gotKey = r.Header.Get("x-api-key")
		gotVer = r.Header.Get("anthropic-version")
		raw, _ := io.ReadAll(r.Body)
		_ = json.Unmarshal(raw, &gotBody)

		w.Header().Set("Content-Type", "text/event-stream")
		if attempts.Add(1) == 1 {
			fmt.Fprint(w, "event: error\n")
			fmt.Fprint(w, `data: {"type":"error","error":{"type":"overloaded_error","message":"Overloaded"}}`+"\n\n")
			return
		}
		fmt.Fprint(w, `data: {"type":"message_start","message":{"usage":{"input_tokens":100,"cache_read_input_tokens":20,"output_tokens":1}}}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"content_block_start","index":0,"content_block":{"type":"thinking","thinking":""}}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"content_block_delta","index":0,"delta":{"type":"thinking_delta","thinking":"思考中"}}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"content_block_delta","index":0,"delta":{"type":"signature_delta","signature":"sig_abc"}}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"content_block_start","index":1,"content_block":{"type":"redacted_thinking","data":"red_xyz"}}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"content_block_start","index":2,"content_block":{"type":"text","text":""}}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"content_block_delta","index":2,"delta":{"type":"text_delta","text":"收到"}}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"content_block_start","index":3,"content_block":{"type":"tool_use","id":"toolu_1","name":"job_list","input":{}}}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"content_block_delta","index":3,"delta":{"type":"input_json_delta","partial_json":""}}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"message_delta","delta":{"stop_reason":"tool_use"},"usage":{"output_tokens":42}}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"message_stop"}`+"\n\n")
	}))
	t.Cleanup(srv.Close)

	c := newLLMClient(llmConfig{
		APIFormat:      llmAPIFormatAnthropic,
		BaseURL:        srv.URL,
		Model:          "claude-sonnet-4-5",
		Key:            "sk-ant-123",
		ThinkingEffort: "high",
	}, t.Logf)
	c.retryWait = func(ctx context.Context, d time.Duration) error { return nil }

	msgs := []chatMessage{
		{Role: "system", Content: "sys"},
		{Role: "user", Content: "go"},
		{
			Role:               "assistant",
			Content:            "prev",
			ReasoningContent:   "old-think",
			ReasoningSignature: "sig_prev",
			RedactedThinking:   []string{"red_prev"},
			ToolCalls: []apiToolCall{
				{ID: "t1", Type: "function", Function: funcSpec{Name: "read_file", Arguments: `{"path":"a.txt"}`}},
				{ID: "t2", Type: "function", Function: funcSpec{Name: "list_dir", Arguments: `{"path":"."}`}},
			},
		},
		{Role: "tool", ToolCallID: "t1", Content: "content-a"},
		{Role: "tool", ToolCallID: "t2", Content: "dir-list"},
	}

	var textBuf, reasonBuf strings.Builder
	res, err := c.Stream(context.Background(), msgs, nil, func(content, reasoning string) {
		textBuf.WriteString(content)
		reasonBuf.WriteString(reasoning)
	}, nil)
	if err != nil {
		t.Fatalf("Anthropic Stream failed: %v", err)
	}
	if attempts.Load() != 2 {
		t.Fatalf("attempts = %d, want 2", attempts.Load())
	}
	if gotPath != "/v1/messages" || gotKey != "sk-ant-123" || gotVer != anthropicAPIVersion {
		t.Fatalf("headers/path mismatch: path=%q key=%q ver=%q", gotPath, gotKey, gotVer)
	}
	if gotBody["system"] != "sys" {
		t.Fatalf("system = %v", gotBody["system"])
	}
	// max_tokens must exceed budget_tokens (24576) when MaxOutput == 0
	if mt, ok := gotBody["max_tokens"].(float64); !ok || mt <= 24576 {
		t.Fatalf("max_tokens = %v, want > 24576", gotBody["max_tokens"])
	}
	// Consecutive tool results must merge into a single user message with 2 tool_result blocks.
	sentMsgs, _ := gotBody["messages"].([]any)
	if len(sentMsgs) != 3 {
		t.Fatalf("merged messages len = %d, want 3 (user, assistant, user[2 tool_result])", len(sentMsgs))
	}
	lastUser, _ := sentMsgs[2].(map[string]any)
	lastBlocks, _ := lastUser["content"].([]any)
	if lastUser["role"] != "user" || len(lastBlocks) != 2 {
		t.Fatalf("last user message = %v", lastUser)
	}

	if textBuf.String() != "收到" || reasonBuf.String() != "思考中" {
		t.Fatalf("deltas mismatch: text=%q reason=%q", textBuf.String(), reasonBuf.String())
	}
	if res.ReasoningSignature != "sig_abc" {
		t.Fatalf("ReasoningSignature = %q, want sig_abc", res.ReasoningSignature)
	}
	if len(res.RedactedThinking) != 1 || res.RedactedThinking[0] != "red_xyz" {
		t.Fatalf("RedactedThinking = %v", res.RedactedThinking)
	}
	if len(res.Calls) != 1 || res.Calls[0].ID != "toolu_1" || res.Calls[0].Name != "job_list" || res.Calls[0].Arguments != "{}" {
		t.Fatalf("calls = %+v", res.Calls)
	}
	if res.Usage == nil || res.Usage.PromptTokens != 120 || res.Usage.CompletionTokens != 42 {
		t.Fatalf("usage = %+v", res.Usage)
	}
}

func TestOpenAIResponsesCodec_DoneOnlyAndRetryableError(t *testing.T) {
	var attempts atomic.Int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "text/event-stream")
		if attempts.Add(1) == 1 {
			fmt.Fprint(w, `data: {"type":"response.failed","response":{"error":{"code":"server_error","message":"boom"}}}`+"\n\n")
			return
		}
		fmt.Fprint(w, `data: {"type":"response.output_item.done","output_index":0,"item":{"type":"function_call","id":"fc_9","call_id":"call_done_1","name":"job_list","arguments":"{}"}}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"response.completed","response":{"usage":{"input_tokens":10,"output_tokens":5}}}`+"\n\n")
	}))
	t.Cleanup(srv.Close)

	c := newLLMClient(llmConfig{
		APIFormat: llmAPIFormatOpenAIResponses,
		BaseURL:   srv.URL,
		Model:     "gpt-5.2-codex",
		Key:       "sk-resp",
	}, t.Logf)
	c.retryWait = func(ctx context.Context, d time.Duration) error { return nil }

	res, err := c.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil, nil, nil)
	if err != nil {
		t.Fatalf("Stream failed: %v", err)
	}
	if attempts.Load() != 2 {
		t.Fatalf("attempts = %d, want 2", attempts.Load())
	}
	if len(res.Calls) != 1 || res.Calls[0].ID != "call_done_1" || res.Calls[0].Name != "job_list" {
		t.Fatalf("calls = %+v", res.Calls)
	}
}

func TestSession_HotSwitchAcrossProtocols(t *testing.T) {
	var chatCalls, anthCalls, respCalls atomic.Int32
	var anthHistoryLen, respInputLen int

	chatSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		chatCalls.Add(1)
		w.Header().Set("Content-Type", "text/event-stream")
		fmt.Fprintf(w, "data: %s\n\n", deltaChunk("chat-reply", "", ""))
		fmt.Fprint(w, "data: [DONE]\n\n")
	}))
	t.Cleanup(chatSrv.Close)

	anthSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		anthCalls.Add(1)
		raw, _ := io.ReadAll(r.Body)
		var body map[string]any
		_ = json.Unmarshal(raw, &body)
		if msgs, ok := body["messages"].([]any); ok {
			anthHistoryLen = len(msgs)
		}
		w.Header().Set("Content-Type", "text/event-stream")
		fmt.Fprint(w, `data: {"type":"message_start","message":{"usage":{"input_tokens":10,"output_tokens":1}}}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"content_block_start","index":0,"content_block":{"type":"text","text":""}}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"content_block_delta","index":0,"delta":{"type":"text_delta","text":"anth-reply"}}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"message_stop"}`+"\n\n")
	}))
	t.Cleanup(anthSrv.Close)

	respSrv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		respCalls.Add(1)
		raw, _ := io.ReadAll(r.Body)
		var body map[string]any
		_ = json.Unmarshal(raw, &body)
		if inp, ok := body["input"].([]any); ok {
			respInputLen = len(inp)
		}
		w.Header().Set("Content-Type", "text/event-stream")
		fmt.Fprint(w, `data: {"type":"response.output_text.delta","delta":"resp-reply"}`+"\n\n")
		fmt.Fprint(w, `data: {"type":"response.completed","response":{"usage":{"input_tokens":20,"output_tokens":5}}}`+"\n\n")
	}))
	t.Cleanup(respSrv.Close)

	ws := t.TempDir()
	provEnv := map[string]llmConfig{
		"p-anth": {ProviderID: "p-anth", APIFormat: llmAPIFormatAnthropic, BaseURL: anthSrv.URL, Model: "claude-sonnet-4-5", Key: "k-anth"},
		"p-resp": {ProviderID: "p-resp", APIFormat: llmAPIFormatOpenAIResponses, BaseURL: respSrv.URL, Model: "gpt-5.2-codex", Key: "k-resp"},
	}
	s, col, lines, stc := newTestSessionCfg(t, llmConfig{
		ProviderID: "p-chat",
		APIFormat:  llmAPIFormatOpenAIChat,
		BaseURL:    chatSrv.URL,
		Model:      "deepseek-chat",
		Key:        "k-chat",
	}, "", ws)
	for id, pc := range provEnv {
		s.providers[id] = pc
	}
	done := runSession(s)

	sendLine(lines, stc, `{"t":"hello","seq":0,"protocol":7,"gui":"test"}`)
	waitFor(t, col, "hello", func(m map[string]any) bool { return m["t"] == "hello" })

	waitIdleFrom := func(from int) {
		deadline := time.Now().Add(3 * time.Second)
		for time.Now().Before(deadline) {
			all := col.all()
			if from < len(all) {
				for _, l := range all[from:] {
					var m map[string]any
					if json.Unmarshal([]byte(l), &m) == nil && m["t"] == "state" && m["value"] == "idle" {
						return
					}
				}
			}
			time.Sleep(5 * time.Millisecond)
		}
		t.Fatalf("timeout waiting for state idle after %d", from)
	}

	// Turn 1: openai-chat
	f1 := col.count()
	sendLine(lines, stc, `{"t":"prompt","seq":1,"client_id":"c1","text":"q1"}`)
	waitIdleFrom(f1)

	// Switch to anthropic
	sendLine(lines, stc, `{"t":"model","seq":2,"id":"sw1","provider":"p-anth"}`)
	waitFor(t, col, "sw1", func(m map[string]any) bool { return m["t"] == "model" && m["id"] == "sw1" && m["ok"] == true })

	// Turn 2: anthropic
	f2 := col.count()
	sendLine(lines, stc, `{"t":"prompt","seq":3,"client_id":"c2","text":"q2"}`)
	waitIdleFrom(f2)

	// Switch to openai-responses
	sendLine(lines, stc, `{"t":"model","seq":4,"id":"sw2","provider":"p-resp"}`)
	waitFor(t, col, "sw2", func(m map[string]any) bool { return m["t"] == "model" && m["id"] == "sw2" && m["ok"] == true })

	// Turn 3: openai-responses
	f3 := col.count()
	sendLine(lines, stc, `{"t":"prompt","seq":5,"client_id":"c3","text":"q3"}`)
	waitIdleFrom(f3)

	close(lines)
	<-done

	if chatCalls.Load() != 1 || anthCalls.Load() != 1 || respCalls.Load() != 1 {
		t.Fatalf("call counts: chat=%d anth=%d resp=%d", chatCalls.Load(), anthCalls.Load(), respCalls.Load())
	}
	if anthHistoryLen != 3 {
		t.Fatalf("anthHistoryLen = %d, want 3 (q1, chat-reply, q2)", anthHistoryLen)
	}
	if respInputLen != 5 {
		t.Fatalf("respInputLen = %d, want 5 (q1, chat-reply, q2, anth-reply, q3)", respInputLen)
	}
}

func TestCodecMultimodalImagePayloads(t *testing.T) {
	img := chatImage{
		MIMEType:   "image/png",
		Base64Data: "iVBORw0KGgo=",
		Path:       "shots/ui.png",
		Width:      100,
		Height:     80,
		RawBytes:   8,
		Detail:     "high",
	}
	msgs := []chatMessage{
		{Role: "system", Content: "sys"},
		{Role: "user", Content: "look"},
		{
			Role: "assistant",
			ToolCalls: []apiToolCall{
				{ID: "c1", Type: "function", Function: funcSpec{Name: "read_image", Arguments: `{"path":"shots/ui.png"}`}},
				{ID: "c2", Type: "function", Function: funcSpec{Name: "read_file", Arguments: `{"path":"a.txt"}`}},
			},
		},
		{Role: "tool", ToolCallID: "c1", Content: "[已读取图片] path=shots/ui.png", Images: []chatImage{img}},
		{Role: "tool", ToolCallID: "c2", Content: "hello"},
	}

	// 1. OpenAI Chat: both tool messages must appear BEFORE the single synthetic user image message.
	rawChat, err := (openaiChatCodec{}).BuildPayload(llmConfig{Model: "gpt-4o"}, msgs, nil)
	if err != nil {
		t.Fatalf("openaiChatCodec.BuildPayload failed: %v", err)
	}
	var chatBody map[string]any
	if err := json.Unmarshal(rawChat, &chatBody); err != nil {
		t.Fatalf("unmarshal chat payload: %v", err)
	}
	chatMsgs, _ := chatBody["messages"].([]any)
	if len(chatMsgs) != 6 {
		t.Fatalf("openai-chat messages len = %d, want 6 (sys, user, asst, tool c1, tool c2, synthetic user)", len(chatMsgs))
	}
	if chatMsgs[3].(map[string]any)["role"] != "tool" || chatMsgs[4].(map[string]any)["role"] != "tool" {
		t.Fatalf("expected consecutive tool messages at idx 3,4: %v", chatMsgs)
	}
	synUser := chatMsgs[5].(map[string]any)
	if synUser["role"] != "user" {
		t.Fatalf("expected synthetic user message at idx 5, got %v", synUser["role"])
	}
	synParts := synUser["content"].([]any)
	if len(synParts) != 2 || synParts[1].(map[string]any)["type"] != "image_url" {
		t.Fatalf("unexpected synthetic user content: %v", synParts)
	}
	iu := synParts[1].(map[string]any)["image_url"].(map[string]any)
	if iu["url"] != "data:image/png;base64,iVBORw0KGgo=" || iu["detail"] != "high" {
		t.Fatalf("unexpected image_url: %v", iu)
	}

	// 2. OpenAI Responses: function_call_output.output is an array of input_text + input_image.
	rawResp, err := (openaiResponsesCodec{}).BuildPayload(llmConfig{Model: "gpt-5"}, msgs, nil)
	if err != nil {
		t.Fatalf("openaiResponsesCodec.BuildPayload failed: %v", err)
	}
	var respBody map[string]any
	if err := json.Unmarshal(rawResp, &respBody); err != nil {
		t.Fatalf("unmarshal responses payload: %v", err)
	}
	respIn := respBody["input"].([]any)
	var foundImgOut bool
	for _, item := range respIn {
		m := item.(map[string]any)
		if m["type"] == "function_call_output" && m["call_id"] == "c1" {
			arr, ok := m["output"].([]any)
			if !ok || len(arr) != 2 {
				t.Fatalf("responses function_call_output output = %T %v", m["output"], m["output"])
			}
			if arr[1].(map[string]any)["type"] != "input_image" ||
				arr[1].(map[string]any)["image_url"] != "data:image/png;base64,iVBORw0KGgo=" {
				t.Fatalf("unexpected responses input_image: %v", arr[1])
			}
			foundImgOut = true
		}
	}
	if !foundImgOut {
		t.Fatalf("missing function_call_output for c1")
	}

	// 3. Anthropic: tool_result.content is an array of text + image, merged with sibling tool_result in one user msg.
	rawAnth, err := (anthropicCodec{}).BuildPayload(llmConfig{Model: "claude-sonnet-4-5"}, msgs, nil)
	if err != nil {
		t.Fatalf("anthropicCodec.BuildPayload failed: %v", err)
	}
	var anthBody map[string]any
	if err := json.Unmarshal(rawAnth, &anthBody); err != nil {
		t.Fatalf("unmarshal anthropic payload: %v", err)
	}
	anthMsgs := anthBody["messages"].([]any)
	lastUser := anthMsgs[len(anthMsgs)-1].(map[string]any)
	trBlocks := lastUser["content"].([]any)
	if len(trBlocks) != 2 {
		t.Fatalf("expected 2 merged tool_result blocks, got %d", len(trBlocks))
	}
	tr0 := trBlocks[0].(map[string]any)
	tr0Content := tr0["content"].([]any)
	if len(tr0Content) != 2 || tr0Content[1].(map[string]any)["type"] != "image" {
		t.Fatalf("unexpected anthropic tool_result content: %v", tr0Content)
	}
	src := tr0Content[1].(map[string]any)["source"].(map[string]any)
	if src["type"] != "base64" || src["media_type"] != "image/png" || src["data"] != "iVBORw0KGgo=" {
		t.Fatalf("unexpected anthropic image source: %v", src)
	}
}

func TestSubagentMessages_MultiProtocolValid(t *testing.T) {
	sess := &session{
		cwd:    "/tmp/ws",
		agents: agentOpts{maxTurns: 4},
	}
	sub := &subagent{
		sess: sess,
		id:   "a1",
		task: "read mod_a/info.txt",
	}

	checkTurn := func(label string, msgs []chatMessage) {
		t.Helper()
		rawAnth, err := (anthropicCodec{}).BuildPayload(llmConfig{Model: "u2-flash"}, msgs, nil)
		if err != nil {
			t.Fatalf("%s anthropic BuildPayload: %v", label, err)
		}
		var anthBody map[string]any
		if err := json.Unmarshal(rawAnth, &anthBody); err != nil {
			t.Fatalf("%s anthropic unmarshal: %v", label, err)
		}
		if sys, _ := anthBody["system"].(string); strings.TrimSpace(sys) == "" {
			t.Fatalf("%s anthropic system should be non-empty", label)
		}
		anthMsgs, _ := anthBody["messages"].([]any)
		if len(anthMsgs) == 0 {
			t.Fatalf("%s anthropic messages should be non-empty", label)
		}
		if firstRole, _ := anthMsgs[0].(map[string]any)["role"].(string); firstRole != "user" {
			t.Fatalf("%s anthropic first message role = %q, want user", label, firstRole)
		}

		rawResp, err := (openaiResponsesCodec{}).BuildPayload(llmConfig{Model: "gpt-5"}, msgs, nil)
		if err != nil {
			t.Fatalf("%s responses BuildPayload: %v", label, err)
		}
		var respBody map[string]any
		if err := json.Unmarshal(rawResp, &respBody); err != nil {
			t.Fatalf("%s responses unmarshal: %v", label, err)
		}
		if instr, _ := respBody["instructions"].(string); strings.TrimSpace(instr) == "" {
			t.Fatalf("%s responses instructions should be non-empty", label)
		}
		respInput, _ := respBody["input"].([]any)
		if len(respInput) == 0 {
			t.Fatalf("%s responses input should be non-empty", label)
		}
		if firstRole, _ := respInput[0].(map[string]any)["role"].(string); firstRole != "user" {
			t.Fatalf("%s responses first input role = %q, want user", label, firstRole)
		}
	}

	// Turn 1: empty history
	checkTurn("turn1", sub.messages())

	// Turn 2: after tool_call + tool result
	sub.history = []chatMessage{
		{
			Role: "assistant",
			ToolCalls: []apiToolCall{{
				ID:       "call_1",
				Type:     "function",
				Function: funcSpec{Name: "read_file", Arguments: `{"path":"mod_a/info.txt"}`},
			}},
		},
		{Role: "tool", ToolCallID: "call_1", Content: "KEY_A=111"},
	}
	checkTurn("turn2", sub.messages())
}

func TestLLMCodecs_ParseFinishReason(t *testing.T) {
	chatSSE := "data: " + deltaChunk("partial", "", "") + "\n\n" +
		`data: {"choices":[{"delta":{},"finish_reason":"length"}]}` + "\n\n" +
		"data: [DONE]\n\n"
	resChat, _, err := (openaiChatCodec{}).ParseSSE(t.Context(), strings.NewReader(chatSSE), nil, nil)
	if err != nil {
		t.Fatalf("openaiChatCodec.ParseSSE: %v", err)
	}
	if resChat.FinishReason != "length" || !isTruncatedFinishReason(resChat.FinishReason) {
		t.Fatalf("openaiChat FinishReason = %q, want length (truncated=true)", resChat.FinishReason)
	}

	anthSSE := "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"usage\":{\"input_tokens\":10,\"output_tokens\":1}}}\n\n" +
		"event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"half\"}}\n\n" +
		"event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"max_tokens\"},\"usage\":{\"output_tokens\":5}}\n\n" +
		"event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n"
	resAnth, _, err := (anthropicCodec{}).ParseSSE(t.Context(), strings.NewReader(anthSSE), nil, nil)
	if err != nil {
		t.Fatalf("anthropicCodec.ParseSSE: %v", err)
	}
	if resAnth.FinishReason != "max_tokens" || !isTruncatedFinishReason(resAnth.FinishReason) {
		t.Fatalf("anthropic FinishReason = %q, want max_tokens (truncated=true)", resAnth.FinishReason)
	}

	respSSE := "event: response.output_text.delta\ndata: {\"type\":\"response.output_text.delta\",\"delta\":\"half\"}\n\n" +
		"event: response.incomplete\ndata: {\"type\":\"response.incomplete\",\"response\":{\"incomplete_details\":{\"reason\":\"max_output_tokens\"},\"usage\":{\"input_tokens\":10,\"output_tokens\":5}}}\n\n"
	resResp, _, err := (openaiResponsesCodec{}).ParseSSE(t.Context(), strings.NewReader(respSSE), nil, nil)
	if err != nil {
		t.Fatalf("openaiResponsesCodec.ParseSSE: %v", err)
	}
	if resResp.FinishReason != "max_output_tokens" || !isTruncatedFinishReason(resResp.FinishReason) {
		t.Fatalf("openaiResponses FinishReason = %q, want max_output_tokens (truncated=true)", resResp.FinishReason)
	}
}


func TestLLMCodecs_CleanEOFWithoutTerminatorRetries(t *testing.T) {
	cases := []struct {
		name      string
		apiFormat string
		partial   string
		complete  string
	}{
		{
			name:      "openai-chat",
			apiFormat: llmAPIFormatOpenAIChat,
			partial:   "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"half\"}}]}\n\n",
			complete:  "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"full\"}}]}\n\ndata: [DONE]\n\n",
		},
		{
			name:      "anthropic",
			apiFormat: llmAPIFormatAnthropic,
			partial:   "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"half\"}}\n\n",
			complete:  "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"full\"}}\n\nevent: message_stop\ndata: {\"type\":\"message_stop\"}\n\n",
		},
		{
			name:      "openai-responses",
			apiFormat: llmAPIFormatOpenAIResponses,
			partial:   "event: response.output_text.delta\ndata: {\"type\":\"response.output_text.delta\",\"delta\":\"half\"}\n\n",
			complete:  "event: response.output_text.delta\ndata: {\"type\":\"response.output_text.delta\",\"delta\":\"full\"}\n\nevent: response.completed\ndata: {\"type\":\"response.completed\",\"response\":{\"usage\":{\"input_tokens\":5,\"output_tokens\":2}}}\n\n",
		},
	}

	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			var attempts atomic.Int32
			srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
				w.Header().Set("Content-Type", "text/event-stream")
				if attempts.Add(1) == 1 {
					fmt.Fprint(w, tc.partial)
					return
				}
				fmt.Fprint(w, tc.complete)
			}))
			t.Cleanup(srv.Close)

			c := newLLMClient(llmConfig{
				APIFormat: tc.apiFormat,
				BaseURL:   srv.URL,
				Model:     "m",
				Key:       "k",
			}, t.Logf)
			c.retryWait = func(ctx context.Context, d time.Duration) error { return nil }

			var retries []llmRetryEvent
			var got strings.Builder
			_, err := c.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil,
				func(content, _ string) { got.WriteString(content) },
				func(ev llmRetryEvent) { retries = append(retries, ev) })
			if err != nil {
				t.Fatalf("expected retry to succeed, got %v", err)
			}
			if attempts.Load() != 2 {
				t.Fatalf("attempts = %d, want 2", attempts.Load())
			}
			if len(retries) != 1 || !retries[0].HadPartialOut || !errors.Is(retries[0].Err, errStreamUnterminated) {
				t.Fatalf("unexpected retry events: %+v", retries)
			}

			// Exhausted retries must fail
			srvFail := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
				w.Header().Set("Content-Type", "text/event-stream")
				fmt.Fprint(w, tc.partial)
			}))
			t.Cleanup(srvFail.Close)
			cFail := newLLMClient(llmConfig{
				APIFormat: tc.apiFormat,
				BaseURL:   srvFail.URL,
				Model:     "m",
				Key:       "k",
			}, t.Logf)
			cFail.maxRetries = 1
			cFail.retryWait = func(ctx context.Context, d time.Duration) error { return nil }
			if _, err := cFail.Stream(context.Background(), []chatMessage{{Role: "user", Content: "hi"}}, nil, nil, nil); err == nil {
				t.Fatalf("expected exhausted unterminated stream to return error")
			}
		})
	}
}

func TestAnthropicCodec_MessageDeltaPreservesCachePromptTokens(t *testing.T) {
	sse := "event: message_start\n" +
		`data: {"type":"message_start","message":{"usage":{"input_tokens":100,"cache_creation_input_tokens":500,"cache_read_input_tokens":2000,"output_tokens":1}}}` + "\n\n" +
		"event: message_delta\n" +
		`data: {"type":"message_delta","delta":{"stop_reason":"end_turn"},"usage":{"input_tokens":100,"output_tokens":50}}` + "\n\n" +
		"event: message_stop\n" +
		`data: {"type":"message_stop"}` + "\n\n"

	res, _, err := (anthropicCodec{}).ParseSSE(t.Context(), strings.NewReader(sse), nil, nil)
	if err != nil {
		t.Fatalf("ParseSSE failed: %v", err)
	}
	if res.Usage == nil || res.Usage.PromptTokens != 2600 || res.Usage.CompletionTokens != 50 {
		t.Fatalf("usage = %+v, want PromptTokens=2600 CompletionTokens=50", res.Usage)
	}
}

func TestOpenAIChatCodec_WireHygiene(t *testing.T) {
	msgs := []chatMessage{
		{Role: "user", Content: "hi"},
		{
			Role:             "assistant",
			Content:          "calling",
			ReasoningContent: "same-turn-thought",
			ToolCalls: []apiToolCall{{
				ID:       "c1",
				Type:     "function",
				Index:    1,
				Function: funcSpec{Name: "read_file", Arguments: `{"path":"a.txt"}`},
			}},
		},
		{Role: "tool", ToolCallID: "c1", Content: "ok"},
		{
			Role:             "assistant",
			Content:          "final",
			ReasoningContent: "no-tool-thought",
		},
	}
	raw, err := (openaiChatCodec{}).BuildPayload(llmConfig{Model: "deepseek-reasoner"}, msgs, nil)
	if err != nil {
		t.Fatalf("BuildPayload failed: %v", err)
	}
	var body map[string]any
	if err := json.Unmarshal(raw, &body); err != nil {
		t.Fatalf("Unmarshal failed: %v", err)
	}
	sentMsgs, _ := body["messages"].([]any)
	asstWithTools, _ := sentMsgs[1].(map[string]any)
	if asstWithTools["reasoning_content"] != "same-turn-thought" {
		t.Fatalf("expected reasoning_content on same-turn assistant with tool_calls, got %v", asstWithTools["reasoning_content"])
	}
	tcs, _ := asstWithTools["tool_calls"].([]any)
	tc0, _ := tcs[0].(map[string]any)
	if _, hasIdx := tc0["index"]; hasIdx {
		t.Fatalf("tool_calls[0] must not contain index, got %v", tc0)
	}
	asstFinal, _ := sentMsgs[3].(map[string]any)
	if _, hasR := asstFinal["reasoning_content"]; hasR {
		t.Fatalf("assistant without tool_calls must not emit reasoning_content, got %v", asstFinal)
	}
}

func TestOpenAIChatCodec_NilToolSchemaFallback(t *testing.T) {
	raw, err := (openaiChatCodec{}).BuildPayload(
		llmConfig{Model: "m"},
		[]chatMessage{{Role: "user", Content: "hi"}},
		[]toolDef{{Name: "ping", Description: "d", Parameters: nil}},
	)
	if err != nil {
		t.Fatalf("BuildPayload failed: %v", err)
	}
	var body map[string]any
	_ = json.Unmarshal(raw, &body)
	tools, _ := body["tools"].([]any)
	fn, _ := tools[0].(map[string]any)["function"].(map[string]any)
	params, _ := fn["parameters"].(map[string]any)
	if params == nil || params["type"] != "object" {
		t.Fatalf("expected object schema fallback, got %v", fn["parameters"])
	}
}

func TestAnthropicCodec_EmptyUserContentDefensive(t *testing.T) {
	raw, err := (anthropicCodec{}).BuildPayload(
		llmConfig{Model: "claude-sonnet-4-5"},
		[]chatMessage{{Role: "user", Content: ""}},
		nil,
	)
	if err != nil {
		t.Fatalf("BuildPayload failed: %v", err)
	}
	var body map[string]any
	_ = json.Unmarshal(raw, &body)
	msgs, _ := body["messages"].([]any)
	blocks, _ := msgs[0].(map[string]any)["content"].([]any)
	b0, _ := blocks[0].(map[string]any)
	if txt, _ := b0["text"].(string); txt == "" {
		t.Fatalf("expected non-empty defensive text block, got %v", b0)
	}
}

func TestModelSwitchAck_EffectiveMaxOutputAndThinkingTruth(t *testing.T) {
	srv := httptest.NewServer(http.NotFoundHandler())
	t.Cleanup(srv.Close)

	ws := t.TempDir()
	s, col, lines, stc := newTestSessionCfg(t, llmConfig{
		BaseURL:    srv.URL,
		Model:      "m0",
		Key:        "k",
		ProviderID: "prov-a",
	}, "", ws)
	s.providers["prov-ant"] = llmConfig{
		Driver: llmDriverOpenAI, APIFormat: llmAPIFormatAnthropic,
		BaseURL: srv.URL, Model: "claude-sonnet-4-5", Key: "k", ProviderID: "prov-ant",
	}
	done := runSession(s)

	sendLine(lines, stc, `{"t":"hello","seq":0,"protocol":7,"gui":"test"}`)
	waitFor(t, col, "hello", func(m map[string]any) bool { return m["t"] == "hello" })

	// 1. Anthropic with MaxOutput:0, ThinkingEffort:"high" -> maxOutput == 28672, thinkingStyle omitted
	sendLine(lines, stc, `{"t":"model","seq":1,"id":"m1","provider":"prov-ant","model":"claude-sonnet-4-5","maxOutput":0,"thinkingStyle":"reasoning_effort","thinkingEffort":"high"}`)
	ack1 := waitFor(t, col, "m1 ack", func(m map[string]any) bool { return m["t"] == "model" && m["id"] == "m1" })
	if ack1["ok"] != true {
		t.Fatalf("m1 ack failed: %v", ack1)
	}
	if ack1["maxOutput"] != float64(28672) {
		t.Fatalf("anthropic maxOutput = %v, want 28672", ack1["maxOutput"])
	}
	if _, hasStyle := ack1["thinkingStyle"]; hasStyle {
		t.Fatalf("anthropic ack must omit thinkingStyle, got %v", ack1["thinkingStyle"])
	}
	if ack1["thinkingEffort"] != "high" {
		t.Fatalf("anthropic thinkingEffort = %v, want high", ack1["thinkingEffort"])
	}

	// 2. openai-chat with unknown thinkingStyle -> both thinkingStyle & thinkingEffort omitted
	sendLine(lines, stc, `{"t":"model","seq":2,"id":"m2","provider":"prov-a","model":"m0","thinkingStyle":"bogus_style","thinkingEffort":"high"}`)
	ack2 := waitFor(t, col, "m2 ack", func(m map[string]any) bool { return m["t"] == "model" && m["id"] == "m2" })
	if ack2["ok"] != true {
		t.Fatalf("m2 ack failed: %v", ack2)
	}
	if _, hasStyle := ack2["thinkingStyle"]; hasStyle {
		t.Fatalf("unknown thinkingStyle must be omitted from ack, got %v", ack2["thinkingStyle"])
	}
	if _, hasEff := ack2["thinkingEffort"]; hasEff {
		t.Fatalf("thinkingEffort with unknown style must be omitted from ack, got %v", ack2["thinkingEffort"])
	}

	sendLine(lines, stc, `{"t":"bye","seq":3}`)
	<-done
}
