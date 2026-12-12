package main

import (
	"bytes"
	"encoding/json"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
	"testing"

	"ecdi-fake-core/internal/wire"
)

func TestCheckpoint_SingleAndMultiEditSameFileInTurn(t *testing.T) {
	ws := t.TempDir()
	target := filepath.Join(ws, "main.go")
	if err := os.WriteFile(target, []byte("package main\nfunc a() int { return 1 }\n"), 0o644); err != nil {
		t.Fatal(err)
	}

	cs := newCheckpointStore(ws, "s-1")
	cs.beginTurn(1, "多次修改同一文件")

	s1 := cs.preparePreWrite("main.go")
	if s1 == nil {
		t.Fatal("preparePreWrite returned nil")
	}
	if res := executeTool("edit_file", map[string]any{
		"path": "main.go", "old_string": "return 1", "new_string": "return 2",
	}, ws); !res.OK {
		t.Fatalf("first edit failed: %s", res.Output)
	}
	cs.recordPreWrite(s1)

	// 同轮第二次修改同一文件：preparePreWrite 应返回 nil（保留首写前快照）
	if s2 := cs.preparePreWrite("main.go"); s2 != nil {
		t.Fatalf("expected nil on second preparePreWrite in same turn, got %+v", s2)
	}
	if res := executeTool("edit_file", map[string]any{
		"path": "main.go", "old_string": "return 2", "new_string": "return 3",
	}, ws); !res.OK {
		t.Fatalf("second edit failed: %s", res.Output)
	}

	cp, _, err := cs.commitTurn()
	if err != nil || cp == nil {
		t.Fatalf("commitTurn failed: cp=%v err=%v", cp, err)
	}
	if len(cp.Diffs) != 1 {
		t.Fatalf("expected 1 diff entry, got %d", len(cp.Diffs))
	}
	if !strings.Contains(cp.Diffs[0].Diff, "-func a() int { return 1 }") ||
		!strings.Contains(cp.Diffs[0].Diff, "+func a() int { return 3 }") {
		t.Fatalf("expected net diff 1 -> 3, got:\n%s", cp.Diffs[0].Diff)
	}

	res, err := cs.rollbackToTurn(1, false)
	if err != nil {
		t.Fatalf("rollbackToTurn failed: %v", err)
	}
	if len(res.RevertedTurns) != 1 || res.RevertedTurns[0] != 1 {
		t.Fatalf("unexpected revertedTurns: %v", res.RevertedTurns)
	}
	got, _ := os.ReadFile(target)
	if string(got) != "package main\nfunc a() int { return 1 }\n" {
		t.Fatalf("file not restored to pre-turn state: %q", string(got))
	}
}

func TestCheckpoint_CreateFileAndRollbackDeletes(t *testing.T) {
	ws := t.TempDir()
	cs := newCheckpointStore(ws, "s-create")
	cs.beginTurn(1, "创建新文件")

	s1 := cs.preparePreWrite("sub/new.txt")
	if s1 == nil || s1.existed {
		t.Fatalf("expected non-existed snapshot, got %+v", s1)
	}
	if res := executeTool("write_file", map[string]any{
		"path": "sub/new.txt", "content": "hello\nworld\n",
	}, ws); !res.OK {
		t.Fatalf("write_file failed: %s", res.Output)
	}
	cs.recordPreWrite(s1)

	cp, _, err := cs.commitTurn()
	if err != nil || cp == nil {
		t.Fatalf("commitTurn failed: %v", err)
	}
	if cp.Diffs[0].Status != "created" || cp.Diffs[0].Added != 2 || cp.Diffs[0].Removed != 0 {
		t.Fatalf("unexpected created diff meta: %+v", cp.Diffs[0])
	}

	res, err := cs.rollbackToTurn(1, false)
	if err != nil {
		t.Fatalf("rollbackToTurn failed: %v", err)
	}
	if len(res.Deleted) != 1 || res.Deleted[0] != "sub/new.txt" {
		t.Fatalf("expected sub/new.txt in deleted, got %v", res.Deleted)
	}
	if _, serr := os.Stat(filepath.Join(ws, "sub/new.txt")); !os.IsNotExist(serr) {
		t.Fatalf("created file should be deleted after rollback")
	}
}

func TestCheckpoint_CascadeRollbackMultipleTurns(t *testing.T) {
	ws := t.TempDir()
	aPath := filepath.Join(ws, "a.txt")
	_ = os.WriteFile(aPath, []byte("v0\n"), 0o644)

	cs := newCheckpointStore(ws, "s-cascade")

	// Turn 1: a.txt -> v1
	cs.beginTurn(1, "turn 1")
	s1 := cs.preparePreWrite("a.txt")
	_ = executeTool("write_file", map[string]any{"path": "a.txt", "content": "v1\n"}, ws)
	cs.recordPreWrite(s1)
	if _, _, err := cs.commitTurn(); err != nil {
		t.Fatal(err)
	}

	// Turn 2: a.txt -> v2, create b.txt
	cs.beginTurn(2, "turn 2")
	s2a := cs.preparePreWrite("a.txt")
	_ = executeTool("write_file", map[string]any{"path": "a.txt", "content": "v2\n"}, ws)
	cs.recordPreWrite(s2a)
	s2b := cs.preparePreWrite("b.txt")
	_ = executeTool("write_file", map[string]any{"path": "b.txt", "content": "b2\n"}, ws)
	cs.recordPreWrite(s2b)
	if _, _, err := cs.commitTurn(); err != nil {
		t.Fatal(err)
	}

	// Turn 3: a.txt -> v3
	cs.beginTurn(3, "turn 3")
	s3 := cs.preparePreWrite("a.txt")
	_ = executeTool("write_file", map[string]any{"path": "a.txt", "content": "v3\n"}, ws)
	cs.recordPreWrite(s3)
	if _, _, err := cs.commitTurn(); err != nil {
		t.Fatal(err)
	}

	// 先回退第 3 轮：应只撤第 3 轮，a.txt 回到 v2
	res3, err := cs.rollbackToTurn(3, false)
	if err != nil {
		t.Fatal(err)
	}
	if len(res3.RevertedTurns) != 1 || res3.RevertedTurns[0] != 3 {
		t.Fatalf("expected only turn 3 reverted, got %v", res3.RevertedTurns)
	}
	got, _ := os.ReadFile(aPath)
	if string(got) != "v2\n" {
		t.Fatalf("expected v2 after reverting turn 3, got %q", string(got))
	}

	// 再从第 1 轮级联回退：应倒序撤 Turn 2 -> Turn 1，a.txt 回到 v0，b.txt 被删除
	res1, err := cs.rollbackToTurn(1, false)
	if err != nil {
		t.Fatal(err)
	}
	if len(res1.RevertedTurns) != 2 || res1.RevertedTurns[0] != 2 || res1.RevertedTurns[1] != 1 {
		t.Fatalf("expected [2, 1], got %v", res1.RevertedTurns)
	}
	got, _ = os.ReadFile(aPath)
	if string(got) != "v0\n" {
		t.Fatalf("expected v0 after cascade rollback, got %q", string(got))
	}
	if _, serr := os.Stat(filepath.Join(ws, "b.txt")); !os.IsNotExist(serr) {
		t.Fatalf("b.txt should be deleted after cascade rollback")
	}
}

func TestCheckpoint_FailedOrDeniedWriteNotRecorded(t *testing.T) {
	ws := t.TempDir()
	cs := newCheckpointStore(ws, "s-noop")
	cs.beginTurn(1, "failed write")

	snap := cs.preparePreWrite("missing.txt")
	if res := executeTool("edit_file", map[string]any{
		"path": "missing.txt", "old_string": "a", "new_string": "b",
	}, ws); res.OK {
		t.Fatal("expected edit_file on missing file to fail")
	}
	// 失败时不调 recordPreWrite
	_ = snap

	cp, _, err := cs.commitTurn()
	if err != nil {
		t.Fatal(err)
	}
	if cp != nil {
		t.Fatalf("expected nil checkpoint when no writes succeeded, got %+v", cp)
	}
	if _, serr := os.Stat(filepath.Join(ws, ".ecdi", "checkpoints")); !os.IsNotExist(serr) {
		t.Fatalf(".ecdi/checkpoints should not be created lazily when no writes occurred")
	}
}

func TestCheckpoint_RejectNonIdleAndInvalidRequests(t *testing.T) {
	isolateMCPDiscovery(t)
	ws := t.TempDir()
	col := &outCollector{}
	lines := make(chan wire.StampedLine, 16)
	var stc atomic.Int32
	stc.Store(wire.CodeIdle)

	sess, err := newSession(
		llmConfig{BaseURL: "http://127.0.0.1:9", Model: "test-model", Key: "k"},
		nil, nil, "", "s-cp-req", ws, "", false, agentOpts{}, "", 0,
		permConfig{mode: permissionAsk},
		lines, &stc, func(string, ...any) {}, col)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		if sess.ctxWriter != nil {
			_ = sess.ctxWriter.Close()
		}
	})

	// 1. running 态拒绝
	sess.handleCheckpoint(wire.GuiMsg{T: "checkpoint", ID: "cp1", Action: "rollback", Turn: 1}, wire.StateRunning)
	// 2. 缺 id 拒绝
	sess.handleCheckpoint(wire.GuiMsg{T: "checkpoint", ID: "", Action: "rollback", Turn: 1}, wire.StateIdle)
	// 3. 未知 action 拒绝
	sess.handleCheckpoint(wire.GuiMsg{T: "checkpoint", ID: "cp2", Action: "unknown", Turn: 1}, wire.StateIdle)
	// 4. 无可撤销检查点拒绝
	sess.handleCheckpoint(wire.GuiMsg{T: "checkpoint", ID: "cp3", Action: "rollback", Turn: 1}, wire.StateIdle)

	var acks []map[string]any
	for _, l := range col.all() {
		var m map[string]any
		if json.Unmarshal([]byte(l), &m) == nil && m["t"] == "checkpoint" && m["phase"] == "rollback" {
			acks = append(acks, m)
		}
	}
	if len(acks) != 4 {
		t.Fatalf("expected 4 rollback acks, got %d", len(acks))
	}
	for i, a := range acks {
		if ok, _ := a["ok"].(bool); ok {
			t.Fatalf("ack[%d] should have ok=false: %v", i, a)
		}
		if msg, _ := a["message"].(string); msg == "" {
			t.Fatalf("ack[%d] ok=false must carry non-empty message: %v", i, a)
		}
	}
}

func TestCheckpoint_ResumeReloadsFromDisk(t *testing.T) {
	ws := t.TempDir()
	fPath := filepath.Join(ws, "note.txt")
	_ = os.WriteFile(fPath, []byte("before\n"), 0o644)

	cs1 := newCheckpointStore(ws, "s-resume-cp")
	cs1.beginTurn(1, "edit note")
	snap := cs1.preparePreWrite("note.txt")
	_ = executeTool("write_file", map[string]any{"path": "note.txt", "content": "after\n"}, ws)
	cs1.recordPreWrite(snap)
	if _, _, err := cs1.commitTurn(); err != nil {
		t.Fatal(err)
	}

	// 模拟重启恢复
	cs2 := newCheckpointStore(ws, "s-resume-cp")
	cs2.loadFromDisk()
	if len(cs2.turns) != 1 || cs2.turns[0].Turn != 1 {
		t.Fatalf("expected 1 reloaded turn, got %+v", cs2.turns)
	}
	if _, err := cs2.rollbackToTurn(1, false); err != nil {
		t.Fatalf("rollback after resume failed: %v", err)
	}
	got, _ := os.ReadFile(fPath)
	if string(got) != "before\n" {
		t.Fatalf("expected restored content after resume rollback, got %q", string(got))
	}
}

func TestCheckpoint_FindFilesAndGrepSkipCheckpointsDir(t *testing.T) {
	ws := t.TempDir()
	_ = os.WriteFile(filepath.Join(ws, "src.txt"), []byte("needle\n"), 0o644)
	cpDir := filepath.Join(ws, ".ecdi", "checkpoints", "s1", "t1", "files")
	if err := os.MkdirAll(cpDir, 0o755); err != nil {
		t.Fatal(err)
	}
	_ = os.WriteFile(filepath.Join(cpDir, "0.bak"), []byte("needle\n"), 0o644)

	ff := executeTool("find_files", map[string]any{}, ws)
	if !ff.OK || strings.Contains(ff.Output, ".ecdi/checkpoints") {
		t.Fatalf("find_files should skip .ecdi/checkpoints, got: %s", ff.Output)
	}
	gr := executeTool("grep", map[string]any{"pattern": "needle"}, ws)
	if !gr.OK || strings.Contains(gr.Output, ".ecdi/checkpoints") {
		t.Fatalf("grep should skip .ecdi/checkpoints, got: %s", gr.Output)
	}
}

func TestCheckpoint_OversizedFileReportedAsSkipped(t *testing.T) {
	ws := t.TempDir()
	bigPath := filepath.Join(ws, "big.bin")
	smallPath := filepath.Join(ws, "small.txt")
	_ = os.WriteFile(bigPath, bytes.Repeat([]byte("A"), checkpointMaxFileBytes+64), 0o644)
	_ = os.WriteFile(smallPath, []byte("v0\n"), 0o644)

	cs := newCheckpointStore(ws, "s-skip")
	cs.beginTurn(1, "mixed big and small")
	sBig := cs.preparePreWrite("big.bin")
	if sBig == nil || !sBig.skipped {
		t.Fatalf("expected skipped snapshot for >2MB file, got %+v", sBig)
	}
	_ = os.WriteFile(bigPath, []byte("overwritten-big"), 0o644)
	cs.recordPreWrite(sBig)

	sSmall := cs.preparePreWrite("small.txt")
	_ = executeTool("write_file", map[string]any{"path": "small.txt", "content": "v1\n"}, ws)
	cs.recordPreWrite(sSmall)

	cp, skipped, err := cs.commitTurn()
	if err != nil || cp == nil {
		t.Fatalf("commitTurn failed: cp=%v err=%v", cp, err)
	}
	if len(skipped) != 1 || skipped[0].Path != "big.bin" {
		t.Fatalf("expected big.bin in skipped, got %+v", skipped)
	}
	res, err := cs.rollbackToTurn(1, false)
	if err != nil {
		t.Fatalf("rollback failed: %v", err)
	}
	if len(res.Skipped) != 1 || res.Skipped[0].Path != "big.bin" {
		t.Fatalf("expected big.bin in rollback skipped, got %+v", res.Skipped)
	}
	gotSmall, _ := os.ReadFile(smallPath)
	if string(gotSmall) != "v0\n" {
		t.Fatalf("small.txt should be restored, got %q", string(gotSmall))
	}
	gotBig, _ := os.ReadFile(bigPath)
	if string(gotBig) != "overwritten-big" {
		t.Fatalf("big.bin should not be modified by rollback, got len=%d", len(gotBig))
	}

	// Turn 2: only oversized file -> cp == nil, skipped == 1
	_ = os.WriteFile(bigPath, bytes.Repeat([]byte("B"), checkpointMaxFileBytes+64), 0o644)
	cs.beginTurn(2, "only big")
	sBig2 := cs.preparePreWrite("big.bin")
	_ = os.WriteFile(bigPath, []byte("overwritten-big-2"), 0o644)
	cs.recordPreWrite(sBig2)
	cp2, skipped2, err := cs.commitTurn()
	if err != nil || cp2 != nil || len(skipped2) != 1 {
		t.Fatalf("expected nil cp and 1 skipped, got cp=%v skipped=%+v err=%v", cp2, skipped2, err)
	}
}

func TestCheckpoint_DriftDetectionAndForceOverride(t *testing.T) {
	ws := t.TempDir()
	aPath := filepath.Join(ws, "a.txt")
	_ = os.WriteFile(aPath, []byte("v0\n"), 0o644)

	cs := newCheckpointStore(ws, "s-drift")
	cs.beginTurn(1, "t1")
	s1 := cs.preparePreWrite("a.txt")
	_ = executeTool("write_file", map[string]any{"path": "a.txt", "content": "v1\n"}, ws)
	cs.recordPreWrite(s1)
	if _, _, err := cs.commitTurn(); err != nil {
		t.Fatal(err)
	}

	// External edit
	_ = os.WriteFile(aPath, []byte("user-manual-edit\n"), 0o644)

	res, err := cs.rollbackToTurn(1, false)
	if !errors.Is(err, errCheckpointDrift) || len(res.Drifted) != 1 || res.Drifted[0] != "a.txt" {
		t.Fatalf("expected drift error for a.txt, got res=%+v err=%v", res, err)
	}
	got, _ := os.ReadFile(aPath)
	if string(got) != "user-manual-edit\n" {
		t.Fatalf("disk should be untouched on drift rejection, got %q", string(got))
	}
	if cs.turns[0].Reverted {
		t.Fatalf("turn should remain non-reverted after drift rejection")
	}

	// Force override succeeds
	if _, err := cs.rollbackToTurn(1, true); err != nil {
		t.Fatalf("force rollback failed: %v", err)
	}
	got, _ = os.ReadFile(aPath)
	if string(got) != "v0\n" {
		t.Fatalf("expected v0 after force rollback, got %q", string(got))
	}
}

func TestCheckpoint_SanitizeIDNoCollisionAndSessionCheck(t *testing.T) {
	if sanitizeCheckpointID("a/b") == sanitizeCheckpointID("a_b") {
		t.Fatalf("sanitizeCheckpointID collided for a/b vs a_b")
	}
	ws := t.TempDir()
	cs1 := newCheckpointStore(ws, "sess-one")
	cs1.beginTurn(1, "t1")
	s1 := cs1.preparePreWrite("f.txt")
	_ = os.WriteFile(filepath.Join(ws, "f.txt"), []byte("x\n"), 0o644)
	cs1.recordPreWrite(s1)
	if _, _, err := cs1.commitTurn(); err != nil {
		t.Fatal(err)
	}

	cs2 := newCheckpointStore(ws, "sess-two")
	cs2.dir = cs1.dir // simulate directory collision
	cs2.loadFromDisk()
	if len(cs2.turns) != 0 {
		t.Fatalf("expected 0 turns when manifest session mismatches, got %d", len(cs2.turns))
	}
}

func TestCheckpoint_WorkspaceSwitchClearsOnlyOnDifferentDir(t *testing.T) {
	isolateMCPDiscovery(t)
	origWd, _ := os.Getwd()
	ws1 := t.TempDir()
	ws2 := t.TempDir()
	col := &outCollector{}
	lines := make(chan wire.StampedLine, 16)
	var stc atomic.Int32
	stc.Store(wire.CodeIdle)

	sess, err := newSession(
		llmConfig{BaseURL: "http://127.0.0.1:9", Model: "test-model", Key: "k"},
		nil, nil, "", "s-ws-cp", ws1, "", false, agentOpts{}, "", 0,
		permConfig{mode: permissionAsk},
		lines, &stc, func(string, ...any) {}, col)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() {
		if sess.ctxWriter != nil {
			_ = sess.ctxWriter.Close()
		}
		if origWd != "" {
			_ = os.Chdir(origWd)
		}
	})

	sess.checkpoints.beginTurn(1, "t1")
	s1 := sess.checkpoints.preparePreWrite("x.txt")
	_ = os.WriteFile(filepath.Join(ws1, "x.txt"), []byte("1\n"), 0o644)
	sess.checkpoints.recordPreWrite(s1)
	if _, _, err := sess.checkpoints.commitTurn(); err != nil {
		t.Fatal(err)
	}

	// Same workspace -> preserved
	sess.handleWorkspace(wire.GuiMsg{T: "workspace", RequestID: "w1", Path: ws1}, wire.StateIdle)
	if len(sess.checkpoints.turns) != 1 {
		t.Fatalf("expected checkpoints preserved on same workspace, got %d", len(sess.checkpoints.turns))
	}

	// Different workspace -> cleared
	sess.handleWorkspace(wire.GuiMsg{T: "workspace", RequestID: "w2", Path: ws2}, wire.StateIdle)
	if len(sess.checkpoints.turns) != 0 {
		t.Fatalf("expected checkpoints cleared on workspace switch, got %d", len(sess.checkpoints.turns))
	}
}
