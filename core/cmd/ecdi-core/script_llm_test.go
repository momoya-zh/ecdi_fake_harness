package main

import (
	"context"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

func TestScriptLLM_ConfigAndSummary(t *testing.T) {
	if got, err := normalizeScriptName(""); err != nil || got != scriptScenarioDemo {
		t.Fatalf("default script = %q, %v", got, err)
	}
	if _, err := normalizeScriptName("unknown"); err == nil {
		t.Fatal("unknown script must fail")
	}
	stream, err := newLLMStreamer(llmConfig{Driver: llmDriverScript, Script: "job"}, nil)
	if err != nil {
		t.Fatal(err)
	}
	if stream.Model() != "script-job" {
		t.Fatalf("model = %q", stream.Model())
	}
	s := stream.(*scriptLLM)
	s.delay = 0
	var text strings.Builder
	res, err := s.Stream(context.Background(), []chatMessage{{Role: "user", Content: "请摘要"}}, nil,
		func(content, reasoning string) { text.WriteString(content) }, nil)
	if err != nil || len(res.Calls) != 0 || res.Usage != nil || !strings.Contains(text.String(), "摘要") {
		t.Fatalf("summary path: res.Calls=%v res.Usage=%v err=%v text=%q", res.Calls, res.Usage, err, text.String())
	}
}

func TestScriptLLM_DemoStateMachineAndIDs(t *testing.T) {
	s, err := newScriptLLM(llmConfig{Driver: llmDriverScript, Script: "demo"})
	if err != nil {
		t.Fatal(err)
	}
	s.delay = 0
	tools := toolDefsFor(false, 0)
	msgs := []chatMessage{{Role: "user", Content: "跑演示"}}
	seen := map[string]bool{}

	nextCall := func() aggregatedCall {
		t.Helper()
		res, err := s.Stream(context.Background(), msgs, tools, nil, nil)
		if err != nil || res.Usage != nil || len(res.Calls) != 1 {
			t.Fatalf("expected one call: res.Calls=%v res.Usage=%v err=%v", res.Calls, res.Usage, err)
		}
		if seen[res.Calls[0].ID] {
			t.Fatalf("duplicate tool_call id %q", res.Calls[0].ID)
		}
		seen[res.Calls[0].ID] = true
		raw := res.Calls[0].Arguments
		var args map[string]any
		if err := json.Unmarshal([]byte(raw), &args); err != nil {
			t.Fatalf("invalid arguments %q: %v", raw, err)
		}
		return res.Calls[0]
	}

	list := nextCall()
	if list.Name != "list_dir" {
		t.Fatalf("first call = %s", list.Name)
	}
	msgs = append(msgs, chatMessage{Role: "assistant", ToolCalls: []apiToolCall{{ID: list.ID, Function: funcSpec{Name: list.Name, Arguments: list.Arguments}}}},
		chatMessage{Role: "tool", ToolCallID: list.ID, Content: "keep.txt"})
	write := nextCall()
	if write.Name != "write_file" || !strings.Contains(write.Arguments, ".ecdi/script-demo.txt") {
		t.Fatalf("second call = %+v", write)
	}
	msgs = append(msgs, chatMessage{Role: "assistant", ToolCalls: []apiToolCall{{ID: write.ID, Function: funcSpec{Name: write.Name, Arguments: write.Arguments}}}},
		chatMessage{Role: "tool", ToolCallID: write.ID, Content: "用户拒绝了该操作。"})
	var final strings.Builder
	res, err := s.Stream(context.Background(), msgs, tools, func(content, reasoning string) { final.WriteString(content) }, nil)
	if err != nil || len(res.Calls) != 0 || !strings.Contains(final.String(), "未创建或覆盖") {
		t.Fatalf("deny final: res.Calls=%v err=%v text=%q", res.Calls, err, final.String())
	}

	// 第二轮从头开始，但完整历史更长 ⇒ id 不得复用第一轮。
	msgs = append(msgs, chatMessage{Role: "assistant", Content: final.String()}, chatMessage{Role: "user", Content: "再跑一次"})
	again := nextCall()
	if again.Name != "list_dir" {
		t.Fatalf("second turn first call = %s", again.Name)
	}
}

func TestScriptLLM_JobUsesReturnedID(t *testing.T) {
	s, _ := newScriptLLM(llmConfig{Driver: llmDriverScript, Script: "job"})
	s.delay = 0
	start := scriptCall("start", "run_command", map[string]any{"command": "echo ok", "background": true})
	startResult := "后台任务 j7 已启动（运行中）。\n命令：echo ok"
	msgs := []chatMessage{
		{Role: "user", Content: "跑后台作业"},
		{Role: "assistant", ToolCalls: []apiToolCall{{ID: start.ID, Function: funcSpec{Name: start.Name, Arguments: start.Arguments}}}},
		{Role: "tool", ToolCallID: start.ID, Content: startResult},
	}
	res, err := s.Stream(context.Background(), msgs, toolDefsFor(false, 0), nil, nil)
	if err != nil || len(res.Calls) != 1 || res.Calls[0].Name != "job_output" || !strings.Contains(res.Calls[0].Arguments, `"job_id":"j7"`) {
		t.Fatalf("job_output must use returned id: res.Calls=%v err=%v", res.Calls, err)
	}
}

func TestScriptLLM_CancelDuringStream(t *testing.T) {
	s, _ := newScriptLLM(llmConfig{Driver: llmDriverScript, Script: "demo"})
	s.delay = 50 * time.Millisecond
	ctx, cancel := context.WithCancel(context.Background())
	first := make(chan struct{})
	done := make(chan error, 1)
	go func() {
		_, err := s.Stream(ctx, []chatMessage{{Role: "user", Content: "跑演示"}}, toolDefsFor(false, 0),
			func(content, reasoning string) {
				select {
				case <-first:
				default:
					close(first)
				}
			}, nil)
		done <- err
	}()
	<-first
	cancel()
	select {
	case err := <-done:
		if !errors.Is(err, context.Canceled) {
			t.Fatalf("cancel error = %v", err)
		}
	case <-time.After(time.Second):
		t.Fatal("script stream ignored cancel")
	}
}

func TestScriptSession_DemoAskAllowAndDeny(t *testing.T) {
	for _, tc := range []struct {
		choice string
		want   bool
	}{{"allow", true}, {"deny", false}} {
		t.Run(tc.choice, func(t *testing.T) {
			ws := t.TempDir()
			if err := os.WriteFile(filepath.Join(ws, "keep.txt"), []byte("real workspace"), 0o644); err != nil {
				t.Fatal(err)
			}
			s, col, lines, stc := newTestSessionCfg(t, llmConfig{
				Driver: llmDriverScript, Script: "demo", Model: "script-demo",
			}, "read_file,list_dir,find_files,grep", ws)
			if s.mcp != nil {
				t.Fatal("script demo must not auto-discover MCP")
			}
			done := runSession(s)
			sendLine(lines, stc, `{"t":"hello","seq":0,"protocol":6,"gui":"test"}`)
			waitFor(t, col, "hello", func(m map[string]any) bool { return m["t"] == "hello" })
			sendLine(lines, stc, `{"t":"prompt","seq":1,"client_id":"p1","text":"跑演示"}`)
			ask := waitFor(t, col, "write ask", func(m map[string]any) bool { return m["t"] == "ask" })
			sendLine(lines, stc, `{"t":"answer","seq":2,"id":`+mustJSON(ask["id"].(string))+`,"choice":"`+tc.choice+`"}`)
			waitFor(t, col, "idle", func(m map[string]any) bool { return m["t"] == "state" && m["value"] == "idle" })
			sendLine(lines, stc, `{"t":"bye","seq":3}`)
			<-done

			msgs := parseAll(t, col)
			assertSeqContinuous(t, msgs)
			assertBlockPairs(t, msgs)
			target := filepath.Join(ws, ".ecdi", "script-demo.txt")
			data, err := os.ReadFile(target)
			if tc.want {
				if err != nil || !strings.Contains(string(data), "批准写入后") {
					t.Fatalf("allow did not write real file: err=%v data=%q", err, data)
				}
			} else if !os.IsNotExist(err) {
				t.Fatalf("deny created file: err=%v data=%q", err, data)
			}
			var listed, final string
			for _, h := range s.history {
				if h.Role == "tool" && strings.Contains(h.Content, "keep.txt") {
					listed = h.Content
				}
				if h.Role == "assistant" && h.Content != "" {
					final = h.Content
				}
			}
			if !strings.Contains(listed, "keep.txt") {
				t.Fatal("script did not receive the real list_dir result")
			}
			if tc.want && !strings.Contains(final, "演示完成") {
				t.Fatalf("allow final = %q", final)
			}
			if !tc.want && !strings.Contains(final, "未创建或覆盖") {
				t.Fatalf("deny final = %q", final)
			}
		})
	}
}

func TestScriptSession_JobRunsRealProcess(t *testing.T) {
	s, col, lines, stc := newTestSessionCfg(t, llmConfig{
		Driver: llmDriverScript, Script: "job", Model: "script-job",
	}, "read_file,list_dir,find_files,grep", t.TempDir())
	done := runSession(s)
	sendLine(lines, stc, `{"t":"hello","seq":0,"protocol":6,"gui":"test"}`)
	waitFor(t, col, "hello", func(m map[string]any) bool { return m["t"] == "hello" })
	sendLine(lines, stc, `{"t":"prompt","seq":1,"client_id":"p1","text":"跑后台作业"}`)
	ask := waitFor(t, col, "job ask", func(m map[string]any) bool { return m["t"] == "ask" })
	sendLine(lines, stc, `{"t":"answer","seq":2,"id":`+mustJSON(ask["id"].(string))+`,"choice":"allow"}`)
	jobEnd := waitFor(t, col, "job end", func(m map[string]any) bool {
		return m["t"] == "job" && m["phase"] == "end"
	})
	waitFor(t, col, "idle", func(m map[string]any) bool { return m["t"] == "state" && m["value"] == "idle" })
	sendLine(lines, stc, `{"t":"bye","seq":3}`)
	<-done

	msgs := parseAll(t, col)
	assertSeqContinuous(t, msgs)
	assertBlockPairs(t, msgs)
	jobID, _ := jobEnd["id"].(string)
	if jobID == "" {
		t.Fatal("job end missing id")
	}
	var sawStart, sawOutput, sawJobOutputTool bool
	for _, m := range msgs {
		if m["t"] == "job" {
			switch m["phase"] {
			case "start":
				sawStart = m["id"] == jobID
			case "output":
				sawOutput = sawOutput || m["id"] == jobID
			}
		}
		if m["t"] == "block_start" && m["kind"] == "tool_call" {
			if name, _ := m["name"].(string); name == "job_output" {
				args, _ := m["args"].(map[string]any)
				sawJobOutputTool = sawJobOutputTool || args["job_id"] == jobID
			}
		}
	}
	if !sawStart || !sawOutput || !sawJobOutputTool {
		t.Fatalf("job chain incomplete: start=%v output=%v job_output=%v", sawStart, sawOutput, sawJobOutputTool)
	}
}
