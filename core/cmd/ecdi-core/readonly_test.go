package main

// readonly_test.go —— 只读命令白名单的判据（2026-12-05）。
//
// ★ 正负成对：每条放行形态都配一条「长得像但不只读」的负例；
//   负例断言的是**结果**（必须 false）与**理由前缀**（防止归因漂移）。
// ★ 元断言：白名单外的程序**零**放行——防「漏判恒真」。
// ★ 单变量 A/B：`skipAskReason` 只改 `autoReadOnlyCmds` 一个自变量。

import (
	"fmt"
	"strings"
	"testing"
	"time"
)

func TestClassifyReadOnlyCommand_Allow(t *testing.T) {
	allow := []string{
		"git status",
		"git status --porcelain",
		"git log -n 5",
		"git log --oneline",
		"git rev-parse HEAD",
		"git ls-files gui",
		"git.exe status",
		"  git   status  ",
	}
	for _, cmd := range allow {
		ok, why := classifyReadOnlyCommand(cmd)
		if !ok {
			t.Errorf("应放行：%q（why=%s）", cmd, why)
		}
	}
}

func TestClassifyReadOnlyCommand_Deny(t *testing.T) {
	// 理由前缀 —— 判据归因：拒绝的方式必须是**预期的那一种**。
	deny := []struct {
		cmd  string
		why  string
		note string
	}{
		{"", "empty", "空命令"},
		{"git", "no-subcommand", "只有程序名"},
		{"git status > out.txt", "shell-metachar", "重定向写文件"},
		{"git status | more", "shell-metachar", "管道"},
		{"git status && del x", "shell-metachar", "命令拼接"},
		{"git status; del x", "shell-metachar", "分号拼接"},
		{"git status $(del x)", "shell-metachar", "命令替换"},
		{`git status "x"`, "shell-metachar", "引号（v1 不接受）"},
		{"git status %TEMP%", "shell-metachar", "cmd 变量展开"},
		{"git -C .. status", "subcommand-not-allowlisted", "全局选项改仓库根"},
		{"git --git-dir=.. status", "subcommand-not-allowlisted", "全局选项改仓库"},
		{"git clone x", "subcommand-not-allowlisted", "写盘子命令"},
		{"git diff", "subcommand-not-allowlisted", "diff 不进 v1"},
		{"git log -p", "forbidden-option", "patch 走 diff 引擎"},
		{"git log -u", "forbidden-option", "-u 等价于 -p"},
		{"git log --patch", "forbidden-option", "同上（长选项）"},
		{"git log --output=o.txt", "forbidden-option", "写文件"},
		{"git log --ext-diff", "forbidden-option", "外部 diff"},
		{`C:\git.exe status`, "program-shape", "路径形态程序名"},
		{"del x", "program-not-allowlisted", "删除"},
		{"cat x", "program-not-allowlisted", "非白名单程序"},
	}
	for _, tc := range deny {
		ok, why := classifyReadOnlyCommand(tc.cmd)
		if ok {
			t.Errorf("应拒绝（%s）：%q", tc.note, tc.cmd)
			continue
		}
		if !strings.HasPrefix(why, tc.why) {
			t.Errorf("%q 理由=%q，期望前缀 %q（%s）", tc.cmd, why, tc.why, tc.note)
		}
	}
}

// TestClassifyReadOnlyCommand_OnlyGitIsAllowlisted：元断言。
// 白名单外的任何程序都必须 false —— 否则「少放」这条纪律名存实亡。
func TestClassifyReadOnlyCommand_OnlyGitIsAllowlisted(t *testing.T) {
	programs := []string{
		"del", "rm", "mv", "move", "copy", "xcopy", "robocopy",
		"python", "py", "go", "node", "npm", "cargo",
		"powershell", "pwsh", "cmd", "bash", "sh",
		"type", "dir", "where", "echo", "find", "findstr",
		"curl", "wget", "gitk", "tortoisegitproc",
	}
	for _, p := range programs {
		if ok, why := classifyReadOnlyCommand(p + " status"); ok {
			t.Errorf("程序 %q 不应被放行（why=%s）", p, why)
		}
	}
}

// TestSkipAskReason_ReadOnly：单变量 A/B —— 只改 autoReadOnlyCmds。
func TestSkipAskReason_ReadOnly(t *testing.T) {
	argsOf := func(cmd string) map[string]any { return map[string]any{"command": cmd} }
	call := aggregatedCall{Name: "run_command", Arguments: `{"command":"git status"}`}

	cases := []struct {
		name    string
		auto    bool
		allowed map[string]bool
		cmd     string
		want    bool
	}{
		{"flag-off-git-status", false, map[string]bool{}, "git status", false},
		{"flag-on-git-status", true, map[string]bool{}, "git status", true},
		{"flag-on-git-log", true, map[string]bool{}, "git log -n 3", true},
		{"flag-on-redirect", true, map[string]bool{}, "git status > x", false},
		{"flag-on-other-program", true, map[string]bool{}, "del x", false},
		{"allow-tools-wins", false, map[string]bool{"run_command": true}, "del x", true},
	}
	for _, tc := range cases {
		s := &session{allowTools: tc.allowed, autoReadOnlyCmds: tc.auto}
		got, _ := s.skipAskReason(call, argsOf(tc.cmd))
		if got != tc.want {
			t.Errorf("%s: skipAskReason=%v，期望 %v", tc.name, got, tc.want)
		}
	}
}

// TestLoopE2E_ReadOnlyCommandAutoAllow：真实会话里的单变量 A/B。
//
// 两臂只改 `autoReadOnlyCmds` 一个自变量，命令与剧本逐字相同：
//   - 开：`git status` 全程 **0 次 ask**，且仍产生 tool_call → tool_result 链；
//   - 关：同命令 **1 次 ask**（＝现状行为未被改动）。
// ★ 不断言 tool_result.ok：本判据只守「门开不开」，执行成败由沙箱/环境决定
//   （测试机可能没装 git、沙箱在 CI 里也可能受限）——避免把环境问题算进判据。
func TestLoopE2E_ReadOnlyCommandAutoAllow(t *testing.T) {
	run := func(t *testing.T, auto bool) []map[string]any {
		t.Helper()
		var recorded [][]byte
		scripts := []sseScript{
			{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"call-git","function":{"name":"run_command","arguments":"{\"command\":\"git status\"}"}}]`)}},
			{chunks: []string{deltaChunk("看完了。", "", "")}},
		}
		srv := newScriptedServer(t, "test-key-123", scripts, &recorded)
		defer srv.Close()

		s, col, lines, stc := newTestSession(t, srv.URL, "", "")
		s.autoReadOnlyCmds = auto
		done := runSession(s)
		sendLine(lines, stc, `{"t":"hello","seq":0,"protocol":6,"gui":"test"}`)
		waitFor(t, col, "hello", func(m map[string]any) bool { return m["t"] == "hello" })
		sendLine(lines, stc, `{"t":"prompt","seq":1,"client_id":"p1","text":"看一下 git 状态"}`)

		byeSeq := 2
		if !auto {
			ask := waitFor(t, col, "ask", func(m map[string]any) bool { return m["t"] == "ask" })
			sendLine(lines, stc, fmt.Sprintf(`{"t":"answer","seq":2,"id":%s,"choice":"allow"}`, mustJSON(ask["id"].(string))))
			byeSeq = 3
		}
		waitFor(t, col, "tool_result", func(m map[string]any) bool {
			return m["t"] == "block_start" && m["kind"] == "tool_result"
		})
		waitFor(t, col, "state idle", func(m map[string]any) bool {
			return m["t"] == "state" && m["value"] == "idle"
		})
		sendLine(lines, stc, fmt.Sprintf(`{"t":"bye","seq":%d}`, byeSeq))
		select {
		case <-done:
		case <-time.After(20 * time.Second):
			t.Fatal("会话未在 20s 内结束")
		}
		return parseAll(t, col)
	}

	countAsk := func(msgs []map[string]any) int {
		n := 0
		for _, m := range msgs {
			if m["t"] == "ask" {
				n++
			}
		}
		return n
	}

	on := run(t, true)
	if n := countAsk(on); n != 0 {
		t.Fatalf("开只读放行后不应再 ask，got %d 次", n)
	}
	// 放行 ≠ 跳过执行：tool_call 与 tool_result 必须都在（证明走的是同一条执行链）。
	var hasCall, hasResult bool
	for _, m := range on {
		if m["t"] == "block_start" && m["kind"] == "tool_call" && m["name"] == "run_command" {
			hasCall = true
		}
		if m["t"] == "block_start" && m["kind"] == "tool_result" {
			hasResult = true
		}
	}
	if !hasCall || !hasResult {
		t.Fatalf("tool_call/tool_result 链不完整：call=%v result=%v", hasCall, hasResult)
	}

	off := run(t, false)
	if n := countAsk(off); n != 1 {
		t.Fatalf("关掉后同一命令应 ask 1 次（现状），got %d 次", n)
	}
}
