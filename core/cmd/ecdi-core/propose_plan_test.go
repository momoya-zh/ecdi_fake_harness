package main

import (
	"encoding/json"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"ecdi-fake-core/internal/wire"
)

func TestProposePlan_ToolDefsOnlyInPlanMode(t *testing.T) {
	s, _, _, _ := newTestSession(t, "http://127.0.0.1:0", "", "")
	hasPropose := func(defs []toolDef) bool {
		for _, d := range defs {
			if d.Name == "propose_plan" {
				return true
			}
		}
		return false
	}

	s.permissionMode = permissionPlan
	if !hasPropose(s.toolDefs()) {
		t.Fatal("plan 模式下 toolDefs() 必须包含 propose_plan")
	}

	for _, mode := range []string{permissionAsk, permissionEdit, permissionAuto} {
		s.permissionMode = mode
		if hasPropose(s.toolDefs()) {
			t.Fatalf("%s 模式下 toolDefs() 不得包含 propose_plan", mode)
		}
	}

	if hasPropose(toolDefsFor(true, 1)) {
		t.Fatal("子代理不得拿到 propose_plan")
	}
}

func TestProposePlan_ValidationAndModeGuard(t *testing.T) {
	s, col, _, _ := newTestSession(t, "http://127.0.0.1:0", "", "")
	s.permissionMode = permissionPlan
	answerCh := make(chan wire.GuiMsg, 1)

	// 缺少 plan 参数：fail-closed，不发 ask
	s.runToolCall(t.Context(), aggregatedCall{
		ID:        "c-bad",
		Name:      "propose_plan",
		Arguments: `{"title":"只写标题"}`,
	}, answerCh)

	for _, m := range parseAll(t, col) {
		if m["t"] == "ask" {
			t.Fatal("参数非法时不得发 ask")
		}
	}

	// 非 plan 模式下调用：fail-closed，不发 ask
	s2, col2, _, _ := newTestSession(t, "http://127.0.0.1:0", "", "")
	s2.permissionMode = permissionEdit
	s2.runToolCall(t.Context(), aggregatedCall{
		ID:        "c-mode",
		Name:      "propose_plan",
		Arguments: `{"title":"T","plan":"P"}`,
	}, make(chan wire.GuiMsg, 1))

	for _, m := range parseAll(t, col2) {
		if m["t"] == "ask" {
			t.Fatal("非 plan 模式下不得发 ask")
		}
	}
}

func TestProposePlan_E2E_ReviseThenApproveEditAndWrite(t *testing.T) {
	var recorded [][]byte
	scripts := []sseScript{
		// Step 1: 模型在 plan 模式下提交第一版方案
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"call-p1","function":{"name":"propose_plan","arguments":"{\"title\":\"第一版方案\",\"plan\":\"1. 写 hello.txt\",\"recommended_mode\":\"edit\"}"}}]`)}},
		// Step 2: 收到修改意见后提交第二版方案
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"call-p2","function":{"name":"propose_plan","arguments":"{\"title\":\"第二版方案\",\"plan\":\"1. 写 hello.txt\\n2. 验证\",\"recommended_mode\":\"edit\"}"}}]`)}},
		// Step 3: 批准切到 edit 后，同一轮内直接调用 write_file（应自动放行，不再弹 ask）
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"call-w1","function":{"name":"write_file","arguments":"{\"path\":\"hello.txt\",\"content\":\"done\\n\"}"}}]`)}},
		// Step 4: 收尾回复
		{chunks: []string{deltaChunk("已完成实施。", "", "")}},
	}
	srv := newScriptedServer(t, "test-key-123", scripts, &recorded)
	defer srv.Close()

	s, col, stdinW, _ := newTestSession(t, srv.URL, "test-key", "")
	s.permissionMode = permissionPlan
	wsDir := t.TempDir()
	wsNorm, _ := wire.NormalizeWorkspace(wsDir)
	s.cwd = wsNorm

	go func() {
		seen := map[string]bool{}
		for {
			for _, m := range parseAll(t, col) {
				if m["t"] == "ask" {
					id, _ := m["id"].(string)
					if id == "" || seen[id] {
						continue
					}
					seen[id] = true
					kind, _ := m["kind"].(string)
					if kind != "plan" {
						t.Errorf("预期 kind=plan，got %q", kind)
					}
					var ans map[string]any
					if len(seen) == 1 {
						ans = map[string]any{"t": "answer", "id": id, "choice": "revise", "text": "补上测试"}
					} else if len(seen) == 2 {
						ans = map[string]any{"t": "answer", "id": id, "choice": "approve_edit"}
					} else {
						t.Errorf("切到 edit 后 write_file 不应再弹第 3 个 ask（id=%s）", id)
						ans = map[string]any{"t": "answer", "id": id, "choice": "allow"}
					}
					b, _ := json.Marshal(ans)
					stdinW <- wire.StampedLine{Text: string(b), St: wire.CodeWaiting}
				}
			}
			time.Sleep(10 * time.Millisecond)
		}
	}()

	s.handlePrompt("请先规划再写 hello.txt", "p1")

	if s.permissionMode != permissionEdit {
		t.Fatalf("批准后 permissionMode 应为 edit，got %q", s.permissionMode)
	}
	data, err := os.ReadFile(filepath.Join(wsDir, "hello.txt"))
	if err != nil || string(data) != "done\n" {
		t.Fatalf("write_file 应在同轮内自动写盘成功，err=%v data=%q", err, string(data))
	}

	sawModePush := false
	for _, m := range parseAll(t, col) {
		if m["t"] == "mode" && m["ok"] == true && m["mode"] == "edit" {
			if askID, _ := m["askId"].(string); askID != "" {
				sawModePush = true
			}
		}
	}
	if !sawModePush {
		t.Fatal("批准后应发出带 askId 的 t:\"mode\" 推送")
	}
}

func TestProposePlan_E2E_ApproveAskRequiresConfirmation(t *testing.T) {
	var recorded [][]byte
	scripts := []sseScript{
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"call-p1","function":{"name":"propose_plan","arguments":"{\"title\":\"方案\",\"plan\":\"写文件\",\"recommended_mode\":\"ask\"}"}}]`)}},
		{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"call-w1","function":{"name":"write_file","arguments":"{\"path\":\"a.txt\",\"content\":\"hi\"}"}}]`)}},
		{chunks: []string{deltaChunk("已拒绝写入。", "", "")}},
	}
	srv := newScriptedServer(t, "test-key-123", scripts, &recorded)
	defer srv.Close()

	s, col, stdinW, _ := newTestSession(t, srv.URL, "test-key", "")
	s.permissionMode = permissionPlan
	wsDir := t.TempDir()
	wsNorm, _ := wire.NormalizeWorkspace(wsDir)
	s.cwd = wsNorm

	var askCount int
	go func() {
		seen := map[string]bool{}
		for {
			for _, m := range parseAll(t, col) {
				if m["t"] == "ask" {
					id, _ := m["id"].(string)
					if id == "" || seen[id] {
						continue
					}
					seen[id] = true
					askCount++
					choice := "approve_ask"
					if askCount >= 2 {
						choice = "deny"
					}
					b, _ := json.Marshal(map[string]any{"t": "answer", "id": id, "choice": choice})
					stdinW <- wire.StampedLine{Text: string(b), St: wire.CodeWaiting}
				}
			}
			time.Sleep(10 * time.Millisecond)
		}
	}()

	s.handlePrompt("规划并写文件", "p1")

	if s.permissionMode != permissionAsk {
		t.Fatalf("批准后 permissionMode 应为 ask，got %q", s.permissionMode)
	}
	if askCount != 2 {
		t.Fatalf("切到 ask 后 write_file 必须再次弹 ask（共 2 次），got %d", askCount)
	}
	if _, err := os.Stat(filepath.Join(wsDir, "a.txt")); err == nil {
		t.Fatal("拒绝后不得写盘")
	}
}

func TestProposePlan_ApproveAutoSandboxGuard(t *testing.T) {
	origCfg := getSandboxConfig()
	t.Cleanup(func() { setSandboxConfig(origCfg) })
	setSandboxConfig(SandboxConfig{Enabled: false})

	opts := buildProposePlanOptions(permissionAuto, false)
	for _, o := range opts {
		if o.Key == "approve_auto" {
			t.Fatal("L1 沙盒关闭时选项中不得包含 approve_auto")
		}
	}

	s, col, _, _ := newTestSession(t, "http://127.0.0.1:0", "", "")
	s.permissionMode = permissionPlan
	answerCh := make(chan wire.GuiMsg, 1)
	go func() {
		for {
			for _, m := range parseAll(t, col) {
				if m["t"] == "ask" {
					id, _ := m["id"].(string)
					answerCh <- wire.GuiMsg{T: "answer", ID: id, Choice: "approve_auto"}
					return
				}
			}
			time.Sleep(5 * time.Millisecond)
		}
	}()

	s.runToolCall(t.Context(), aggregatedCall{
		ID:        "c-auto-fail",
		Name:      "propose_plan",
		Arguments: `{"title":"T","plan":"P"}`,
	}, answerCh)

	if s.permissionMode != permissionPlan {
		t.Fatalf("沙盒未就绪时强制选 approve_auto 应保持 plan 模式，got %q", s.permissionMode)
	}
	for _, m := range parseAll(t, col) {
		if m["t"] == "mode" {
			t.Fatal("沙盒未就绪时不得发出 t:\"mode\"")
		}
		if m["t"] == "delta" {
			if txt, _ := m["text"].(string); strings.Contains(txt, "无法切换到 auto 模式") {
				return
			}
		}
	}
	t.Fatal("应返回无法切换到 auto 模式的明确提示")
}
