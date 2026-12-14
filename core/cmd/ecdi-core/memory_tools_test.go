package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"ecdi-fake-core/internal/wire"
)

func TestWorkspaceMemory_AgentsRepoAndTopicsSeparation(t *testing.T) {
	isolateMCPDiscovery(t)
	ws := t.TempDir()
	if err := os.WriteFile(filepath.Join(ws, "AGENTS.md"), []byte("Repo Contract Only"), 0o644); err != nil {
		t.Fatal(err)
	}
	topicsDir := filepath.Join(ws, ".ecdi", "memory", "topics")
	if err := os.MkdirAll(topicsDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(topicsDir, "build.md"), []byte("---\ntype: project_fact\nsummary: Use cmake\n---\n\nBuild body"), 0o644); err != nil {
		t.Fatal(err)
	}

	col := &outCollector{}
	lines := make(chan wire.StampedLine, 64)
	var stc atomic.Int32
	stc.Store(wire.CodeIdle)

	sess, err := newSession(
		llmConfig{BaseURL: "http://127.0.0.1:9", Model: "test-model", Key: "k", Context: 20000},
		nil, nil, "", "s-mem-sep", ws, false, agentOpts{}, "", 0, permConfig{}, lines, &stc,
		func(string, ...any) {}, col)
	if err != nil {
		t.Fatalf("newSession: %v", err)
	}
	t.Cleanup(func() {
		if sess.ctxWriter != nil {
			_ = sess.ctxWriter.Close()
		}
	})

	msgs := parseAll(t, col)
	mems, ok := msgs[0]["memories"].([]any)
	if !ok || len(mems) != 2 {
		t.Fatalf("expected 2 memory items in hello, got %v", msgs[0]["memories"])
	}
	m0 := mems[0].(map[string]any)
	m1 := mems[1].(map[string]any)
	if m0["name"] != "AGENTS.md" || m0["source"] != "repo" || m0["readonly"] != true {
		t.Fatalf("unexpected AGENTS.md item: %v", m0)
	}
	if m1["name"] != "topics/build.md" || m1["kind"] != "topic" {
		t.Fatalf("unexpected topic item: %v", m1)
	}

	sysContent := sess.buildRequestMessages()[0].Content
	if !strings.Contains(sysContent, "## 项目契约 (AGENTS.md)") || !strings.Contains(sysContent, "Repo Contract Only") {
		t.Fatalf("system prompt missing AGENTS.md section: %s", sysContent)
	}
	if !strings.Contains(sysContent, "Use cmake") || strings.Contains(sysContent, "Build body") {
		t.Fatalf("system prompt should contain topic summary but not full topic body: %s", sysContent)
	}
}

func TestWorkspaceMemory_EditModeAutoSaveNoticeAndRollback(t *testing.T) {
	isolateMCPDiscovery(t)
	ws := t.TempDir()

	var recorded [][]byte
	srv := newScriptedServer(t, "test-key-123", []sseScript{
		{chunks: []string{deltaChunk("", "",
			`[{"index":0,"id":"call_ms1","function":{"name":"memory_save","arguments":"{\"slug\":\"test-rule\",\"type\":\"decision\",\"summary\":\"Always run tests\",\"content\":\"Run go test before push.\"}"}}]`)}},
		{chunks: []string{deltaChunk("已自动记住。", "", "")}},
	}, &recorded)
	t.Cleanup(srv.Close)

	col := &outCollector{}
	lines := make(chan wire.StampedLine, 64)
	var stc atomic.Int32
	stc.Store(wire.CodeIdle)

	s, err := newSession(
		llmConfig{BaseURL: srv.URL, Model: "test-model", Key: "test-key-123"},
		[]string{"read_file"}, nil, "", "s-mem-auto", ws, false, agentOpts{}, "", 0,
		permConfig{mode: permissionEdit}, lines, &stc, func(string, ...any) {}, col)
	if err != nil {
		t.Fatalf("newSession: %v", err)
	}
	done := runSession(s)
	sendLine(lines, &stc, `{"t":"hello","seq":0,"protocol":7,"gui":"test"}`)
	waitFor(t, col, "hello", func(m map[string]any) bool { return m["t"] == "hello" })

	sendLine(lines, &stc, `{"t":"prompt","seq":1,"client_id":"p1","text":"记住这个规则"}`)
	waitFor(t, col, "state idle", func(m map[string]any) bool {
		return m["t"] == "state" && m["value"] == "idle"
	})

	// Verify auto-write notice & t:"memories" emitted without ask
	msgs := parseAll(t, col)
	var sawNotice, sawMemories, sawAsk bool
	for _, m := range msgs {
		if m["t"] == "ask" {
			sawAsk = true
		}
		if m["t"] == "block_start" && m["kind"] == "system" {
			if txt, _ := m["text"].(string); strings.Contains(txt, "[记忆已自动写入]") {
				sawNotice = true
			}
		}
		if m["t"] == "memories" {
			sawMemories = true
		}
	}
	if sawAsk {
		t.Fatal("edit mode should auto-allow memory_save without ask")
	}
	if !sawNotice || !sawMemories {
		t.Fatalf("expected auto-write notice (%v) and t:memories (%v)", sawNotice, sawMemories)
	}

	topicPath := filepath.Join(ws, ".ecdi", "memory", "topics", "test-rule.md")
	if _, err := os.Stat(topicPath); err != nil {
		t.Fatalf("expected topic file to exist: %v", err)
	}

	// Rollback turn 1 should remove the created topic file and emit t:"memories"
	sendLine(lines, &stc, `{"t":"checkpoint","id":"rb-1","action":"rollback","turn":1,"force":true}`)
	waitFor(t, col, "rollback ack", func(m map[string]any) bool {
		return m["t"] == "checkpoint" && m["phase"] == "rollback" && m["ok"] == true
	})

	sendLine(lines, &stc, `{"t":"bye","seq":3}`)
	<-done

	if _, err := os.Stat(topicPath); !os.IsNotExist(err) {
		t.Fatalf("expected topic file removed after rollback, err=%v", err)
	}
}

func TestWorkspaceMemory_AskModeDiffAndDeny(t *testing.T) {
	isolateMCPDiscovery(t)
	ws := t.TempDir()

	var recorded [][]byte
	srv := newScriptedServer(t, "test-key-123", []sseScript{
		{chunks: []string{deltaChunk("", "",
			`[{"index":0,"id":"call_ms_ask","function":{"name":"memory_save","arguments":"{\"slug\":\"ask-rule\",\"type\":\"preference\",\"summary\":\"Prefer short replies\",\"content\":\"Keep it brief.\"}"}}]`)}},
		{chunks: []string{deltaChunk("已取消写入。", "", "")}},
	}, &recorded)
	t.Cleanup(srv.Close)

	s, col, lines, stc := newTestSession(t, srv.URL, "read_file", ws)
	done := runSession(s)
	sendLine(lines, stc, `{"t":"hello","seq":0,"protocol":7,"gui":"test"}`)
	waitFor(t, col, "hello", func(m map[string]any) bool { return m["t"] == "hello" })

	sendLine(lines, stc, `{"t":"prompt","seq":1,"client_id":"p1","text":"记住偏好"}`)
	askMsg := waitFor(t, col, "ask", func(m map[string]any) bool { return m["t"] == "ask" })
	detail, _ := askMsg["detail"].(map[string]any)
	if detail == nil || detail["tool"] != "write_file" || detail["diff"] == "" {
		t.Fatalf("expected write_file detail with diff on memory_save ask, got %v", askMsg["detail"])
	}
	askID, _ := askMsg["id"].(string)
	ans, _ := json.Marshal(map[string]any{"t": "answer", "seq": 2, "id": askID, "choice": "deny"})
	sendLine(lines, stc, string(ans))

	waitFor(t, col, "state idle", func(m map[string]any) bool {
		return m["t"] == "state" && m["value"] == "idle"
	})
	sendLine(lines, stc, `{"t":"bye","seq":3}`)
	<-done

	if _, err := os.Stat(filepath.Join(ws, ".ecdi", "memory", "topics", "ask-rule.md")); !os.IsNotExist(err) {
		t.Fatal("denied memory_save must not write to disk")
	}
}

func TestWorkspaceMemory_PlannerAllowedAndWorkspaceSwitch(t *testing.T) {
	isolateMCPDiscovery(t)
	origWD, _ := os.Getwd()
	ws1 := t.TempDir()
	ws2 := t.TempDir()
	t.Cleanup(func() { _ = os.Chdir(origWD) })
	if err := os.WriteFile(filepath.Join(ws2, "AGENTS.md"), []byte("WS2 Contract"), 0o644); err != nil {
		t.Fatal(err)
	}

	var recorded [][]byte
	srv := newScriptedServer(t, "test-key-123", []sseScript{
		{chunks: []string{deltaChunk("", "",
			`[{"index":0,"id":"call_plan_mem","function":{"name":"memory_save","arguments":"{\"slug\":\"arch-choice\",\"type\":\"decision\",\"summary\":\"Use SQLite\",\"content\":\"Chosen in planner.\"}"}}]`)}},
		{chunks: []string{deltaChunk("规划阶段已记录决策。", "", "")}},
	}, &recorded)
	t.Cleanup(srv.Close)

	col := &outCollector{}
	lines := make(chan wire.StampedLine, 64)
	var stc atomic.Int32
	stc.Store(wire.CodeIdle)

	ocfg := orchConfig{
		enabled:  true,
		approval: orchApprovalAuto,
		executor: llmConfig{Driver: llmDriverOpenAI, APIFormat: llmAPIFormatOpenAIChat, BaseURL: srv.URL, Model: "exec-m", Key: "test-key-123"},
	}
	s, err := newSessionWithOrch(
		llmConfig{Driver: llmDriverOpenAI, APIFormat: llmAPIFormatOpenAIChat, BaseURL: srv.URL, Model: "plan-m", Key: "test-key-123"},
		[]string{"read_file"}, nil, "", "s-plan-mem", ws1, false, agentOpts{}, "", 0,
		permConfig{mode: permissionEdit}, ocfg, lines, &stc, func(string, ...any) {}, col)
	if err != nil {
		t.Fatalf("newSessionWithOrch: %v", err)
	}
	done := runSession(s)
	sendLine(lines, &stc, `{"t":"hello","seq":0,"protocol":7,"gui":"test"}`)
	waitFor(t, col, "hello", func(m map[string]any) bool { return m["t"] == "hello" })

	sendLine(lines, &stc, `{"t":"prompt","seq":1,"client_id":"p1","text":"记录架构决策"}`)
	waitFor(t, col, "state idle", func(m map[string]any) bool {
		return m["t"] == "state" && m["value"] == "idle"
	})

	if _, err := os.Stat(filepath.Join(ws1, ".ecdi", "memory", "topics", "arch-choice.md")); err != nil {
		t.Fatalf("Planner should be allowed to save memory in edit mode: %v", err)
	}

	// Switch to ws2 -> should emit t:"memories" with ws2's AGENTS.md and zero ws1 leakage
	wsMsg, _ := json.Marshal(map[string]any{"t": "workspace", "seq": 2, "request_id": "ws-2", "path": ws2})
	sendLine(lines, &stc, string(wsMsg))
	waitFor(t, col, "workspace ack", func(m map[string]any) bool {
		return m["t"] == "workspace" && m["request_id"] == "ws-2" && m["ok"] == true
	})

	// Give a tiny moment for memories message emitted right before workspace ack
	time.Sleep(20 * time.Millisecond)
	msgs := parseAll(t, col)
	var lastMemories map[string]any
	for _, m := range msgs {
		if m["t"] == "memories" {
			lastMemories = m
		}
	}
	if lastMemories == nil {
		t.Fatal("expected t:memories on workspace switch")
	}
	items, _ := lastMemories["items"].([]any)
	if len(items) != 1 || items[0].(map[string]any)["name"] != "AGENTS.md" {
		t.Fatalf("expected only ws2 AGENTS.md after workspace switch, got %v", items)
	}

	sendLine(lines, &stc, `{"t":"bye","seq":3}`)
	<-done
}

func TestWorkspaceMemory_DeleteNoticeRollbackAndStaleSearch(t *testing.T) {
	isolateMCPDiscovery(t)
	ws := t.TempDir()
	topicsDir := filepath.Join(ws, ".ecdi", "memory", "topics")
	if err := os.MkdirAll(topicsDir, 0o755); err != nil {
		t.Fatal(err)
	}
	topicPath := filepath.Join(topicsDir, "old-note.md")
	if err := os.WriteFile(topicPath, []byte("---\ntype: pitfall\nsummary: Stale note\nrefs: [\"gone.txt\"]\n---\n\nOld body\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(ws, ".ecdi", "memory", "MEMORY.md"), []byte("# 记忆\n"), 0o644); err != nil {
		t.Fatal(err)
	}

	var recorded [][]byte
	srv := newScriptedServer(t, "test-key-123", []sseScript{
		{chunks: []string{deltaChunk("", "",
			`[{"index":0,"id":"call_ms_srch","function":{"name":"memory_search","arguments":"{\"query\":\"Stale\"}"}}]`)}},
		{chunks: []string{deltaChunk("", "",
			`[{"index":0,"id":"call_ms_del","function":{"name":"memory_delete","arguments":"{\"slug\":\"old-note\"}"}}]`)}},
		{chunks: []string{deltaChunk("已删除。", "", "")}},
	}, &recorded)
	t.Cleanup(srv.Close)

	col := &outCollector{}
	lines := make(chan wire.StampedLine, 64)
	var stc atomic.Int32
	stc.Store(wire.CodeIdle)

	s, err := newSession(
		llmConfig{BaseURL: srv.URL, Model: "test-model", Key: "test-key-123"},
		[]string{"read_file"}, nil, "", "s-mem-del", ws, false, agentOpts{}, "", 0,
		permConfig{mode: permissionEdit}, lines, &stc, func(string, ...any) {}, col)
	if err != nil {
		t.Fatalf("newSession: %v", err)
	}
	done := runSession(s)
	sendLine(lines, &stc, `{"t":"hello","seq":0,"protocol":7,"gui":"test"}`)
	waitFor(t, col, "hello", func(m map[string]any) bool { return m["t"] == "hello" })

	sendLine(lines, &stc, `{"t":"prompt","seq":1,"client_id":"p1","text":"查一下并删掉"}`)
	waitFor(t, col, "state idle", func(m map[string]any) bool {
		return m["t"] == "state" && m["value"] == "idle"
	})

	if _, err := os.Stat(topicPath); !os.IsNotExist(err) {
		t.Fatalf("expected old-note.md deleted, err=%v", err)
	}

	msgs := parseAll(t, col)
	var sawDelNotice, sawStale bool
	for _, m := range msgs {
		if m["t"] == "block_start" && m["kind"] == "system" {
			if txt, _ := m["text"].(string); strings.Contains(txt, "[记忆已自动删除]") {
				sawDelNotice = true
			}
		}
		if m["t"] == "delta" {
			if txt, _ := m["text"].(string); strings.Contains(txt, "[待复核: gone.txt]") {
				sawStale = true
			}
		}
	}
	if !sawDelNotice || !sawStale {
		t.Fatalf("expected delete notice (%v) and stale search output (%v)", sawDelNotice, sawStale)
	}

	// Rollback turn 1 should restore the deleted topic file
	sendLine(lines, &stc, `{"t":"checkpoint","id":"rb-del","action":"rollback","turn":1,"force":true}`)
	waitFor(t, col, "rollback ack", func(m map[string]any) bool {
		return m["t"] == "checkpoint" && m["phase"] == "rollback" && m["ok"] == true
	})

	sendLine(lines, &stc, `{"t":"bye","seq":3}`)
	<-done

	if _, err := os.Stat(topicPath); err != nil {
		t.Fatalf("expected old-note.md restored after rollback: %v", err)
	}
}
