package main

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"ecdi-fake-core/internal/wire"
)

func TestParseAskUserArgs(t *testing.T) {
	req, err := parseAskUserArgs(map[string]any{
		"question": "选择方案？",
		"options": []any{
			map[string]any{"label": "方案 A", "description": "轻量"},
			"方案 B",
		},
		"multi_select": true,
		"allow_custom": false,
	})
	if err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
	if req.Question != "选择方案？" || len(req.Options) != 2 || !req.MultiSelect || req.AllowCustom {
		t.Fatalf("parsed req mismatch: %+v", req)
	}
	if req.Options[0].Key != "1" || req.Options[0].Description != "轻量" || req.Options[1].Key != "2" || req.Options[1].Label != "方案 B" {
		t.Fatalf("options mismatch: %+v", req.Options)
	}

	badCases := []map[string]any{
		{},
		{"question": "  ", "options": []any{"a", "b"}},
		{"question": "q", "options": []any{"only-one"}},
		{"question": "q", "options": []any{"1", "2", "3", "4", "5", "6", "7"}},
		{"question": "q", "options": []any{map[string]any{"label": ""}, "b"}},
		{"question": "q", "options": []any{map[string]any{"key": "x", "label": "a"}, map[string]any{"key": "x", "label": "b"}}},
	}
	for i, bc := range badCases {
		if _, err := parseAskUserArgs(bc); err == nil {
			t.Errorf("badCase[%d] expected error, got nil", i)
		}
	}
}

func TestFormatAskUserResult(t *testing.T) {
	req := askUserReq{
		Question: "选哪个？",
		Options: []askUserOption{
			{Key: "1", Label: "SQLite"},
			{Key: "2", Label: "JSONL"},
		},
	}

	res1, sum1 := formatAskUserResult(req, wire.GuiMsg{Choice: "1"})
	if !res1.OK || sum1 != "已回答" || !strings.Contains(res1.Output, "[1] SQLite") {
		t.Fatalf("single mismatch: res=%+v sum=%q", res1, sum1)
	}

	res2, sum2 := formatAskUserResult(req, wire.GuiMsg{Choice: "multi", Choices: []string{"1", "2"}, Text: "加索引"})
	if !res2.OK || sum2 != "已回答" || !strings.Contains(res2.Output, "[1] SQLite") || !strings.Contains(res2.Output, "[2] JSONL") || !strings.Contains(res2.Output, "加索引") {
		t.Fatalf("multi mismatch: res=%+v sum=%q", res2, sum2)
	}

	res3, sum3 := formatAskUserResult(req, wire.GuiMsg{Choice: "custom", Text: "用内存"})
	if !res3.OK || sum3 != "已回答" || !strings.Contains(res3.Output, "用内存") {
		t.Fatalf("custom mismatch: res=%+v sum=%q", res3, sum3)
	}

	res4, sum4 := formatAskUserResult(req, wire.GuiMsg{Choice: "dismiss"})
	if !res4.OK || sum4 != "已跳过" || !strings.Contains(res4.Output, "跳过") {
		t.Fatalf("dismiss mismatch: res=%+v sum=%q", res4, sum4)
	}
}

func TestLoopE2E_AskUserClarify(t *testing.T) {
	var turn atomic.Int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "text/event-stream")
		n := turn.Add(1)
		if n == 1 {
			args := `{"question":"要哪种存储？","options":[{"label":"SQLite","description":"本地库"},{"label":"JSONL"}],"multi_select":true,"allow_custom":true}`
			b, _ := json.Marshal(args)
			tc := `[{"index":0,"id":"call_clarify_1","function":{"name":"ask_user","arguments":` + string(b) + `}}]`
			_, _ = w.Write([]byte("data: " + deltaChunk("", "", tc) + "\n\ndata: [DONE]\n\n"))
			return
		}
		_, _ = w.Write([]byte("data: " + deltaChunk("收到，按你的选择继续。", "", "") + "\n\ndata: [DONE]\n\n"))
	}))
	t.Cleanup(srv.Close)

	ws := t.TempDir()
	s, col, lines, stc := newTestSessionCfg(t, llmConfig{
		BaseURL: srv.URL,
		Model:   "test-model",
		Key:     "k",
	}, "", ws)
	s.permissionMode = permissionPlan // must still work in plan mode
	done := runSession(s)

	sendLine(lines, stc, `{"t":"hello","seq":0,"protocol":7,"gui":"test"}`)
	waitFor(t, col, "hello", func(m map[string]any) bool { return m["t"] == "hello" })

	sendLine(lines, stc, `{"t":"prompt","seq":1,"client_id":"p1","text":"帮我设计存储"}`)
	askMsg := waitFor(t, col, "clarify ask", func(m map[string]any) bool {
		return m["t"] == "ask" && m["kind"] == "clarify"
	})
	askID, _ := askMsg["id"].(string)
	if askID == "" || askMsg["multiSelect"] != true || askMsg["allowCustom"] != true {
		t.Fatalf("unexpected clarify ask msg: %v", askMsg)
	}
	waitFor(t, col, "state waiting", func(m map[string]any) bool {
		return m["t"] == "state" && m["value"] == "waiting"
	})

	sendLine(lines, stc, `{"t":"answer","seq":2,"id":"`+askID+`","choice":"multi","choices":["1","2"],"text":"顺便加单测"}`)
	tr := waitFor(t, col, "tool_result", func(m map[string]any) bool {
		return m["t"] == "delta" && strings.Contains(asString(m["text"]), "顺便加单测")
	})
	_ = tr
	waitFor(t, col, "idle", func(m map[string]any) bool {
		return m["t"] == "state" && m["value"] == "idle"
	})

	close(lines)
	select {
	case <-done:
	case <-time.After(3 * time.Second):
		t.Fatal("session did not exit")
	}
}

func asString(v any) string {
	s, _ := v.(string)
	return s
}
