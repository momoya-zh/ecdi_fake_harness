package main

// permission_test.go —— 权限模式（协议 v7 §3.15 / I15）的判据。
//
// ★ 正负成对：
//   · `edit` 放行**写工具**，同一条命令必须仍 ask（不能把 edit 误当全自动）；
//   · `.git/` 与越界路径必须回到 ask（放行面是「工作区里的源码」，不是「一切路径」）；
//   · 失败 ack 必须回报**当前仍在生效**的档（猜错方向 = 少一层确认）。
// ★ 单变量 A/B：两臂只改 `permissionMode`，剧本与命令逐字相同。

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"ecdi-fake-core/internal/wire"
)

func TestIsProtectedWritePath(t *testing.T) {
	root := t.TempDir()
	cases := []struct {
		path string
		want bool
		note string
	}{
		{"README.md", false, "工作区普通文件"},
		{"gui/src/App.cpp", false, "子目录普通文件"},
		{".ecdi/memory/notes.md", false, ".ecdi 记忆是合法写入目标"},
		{".git/config", true, "git 配置（可写 hooks / 别名）"},
		{".git", true, "目录本身"},
		{"sub/.git/hooks/pre-commit", true, "子模块的 .git"},
		{"A/.GIT/x", true, "Windows 大小写不敏感"},
		{".git./config", true, "Windows 尾点归一到 .git"},
		{".git /hooks/pre-commit", true, "Windows 尾空格归一到 .git"},
		{"../outside.txt", true, "越界"},
		{"", true, "空路径（说不清在哪 ⇒ 受保护）"},
	}
	for _, tc := range cases {
		got := isProtectedWritePath(root, tc.path)
		if got != tc.want {
			t.Errorf("%q（%s）: 受保护=%v，期望 %v", tc.path, tc.note, got, tc.want)
		}
	}
	// 符号链接指向 .git/hooks：必须按真实路径拦住
	gitHooks := filepath.Join(root, ".git", "hooks")
	if err := os.MkdirAll(gitHooks, 0o755); err == nil {
		linkPath := filepath.Join(root, "innocent-dir")
		if err := os.Symlink(gitHooks, linkPath); err == nil {
			if !isProtectedWritePath(root, "innocent-dir/post-checkout") {
				t.Errorf("指向 .git/hooks 的工作区符号链接必须按受保护处理")
			}
		}
	}
}

func TestNewSession_HelloMatchesInitialPermissionMode(t *testing.T) {
	isolateMCPDiscovery(t)
	tmpDir := t.TempDir()
	col := &outCollector{}
	lines := make(chan wire.StampedLine, 64)
	var stc atomic.Int32
	stc.Store(wire.CodeIdle)

	sess, err := newSession(
		llmConfig{BaseURL: "http://127.0.0.1:9", Model: "test-model", Key: "k"},
		nil, nil, "", "s-perm-init", tmpDir, "", false, agentOpts{}, "", 0,
		permConfig{mode: permissionEdit, autoReadOnlyCmds: true},
		lines, &stc, func(string, ...any) {}, col)
	if err != nil {
		t.Fatalf("newSession: %v", err)
	}
	t.Cleanup(func() {
		if sess.ctxWriter != nil {
			_ = sess.ctxWriter.Close()
		}
	})
	msgs := parseAll(t, col)
	if len(msgs) == 0 || msgs[0]["t"] != "hello" {
		t.Fatalf("首条消息必须是 hello: %v", msgs)
	}
	if got := msgs[0]["permission"]; got != permissionEdit {
		t.Fatalf("hello.permission=%v，期望 %q（必须与初始档位一致）", got, permissionEdit)
	}
	if !sess.autoReadOnlyCmds {
		t.Fatalf("autoReadOnlyCmds 应在 newSession 中同步落位")
	}
}

func TestSkipAskReason_PermissionEdit(t *testing.T) {
	call := func(name string, args map[string]any) aggregatedCall {
		return aggregatedCall{Name: name, Arguments: ""}
	}
	cases := []struct {
		name  string
		mode  string
		tool  string
		args  map[string]any
		want  bool
		label string
	}{
		{"edit-write", permissionEdit, "write_file", map[string]any{"path": "a.txt"}, true, "写文件自动放行"},
		{"edit-edit", permissionEdit, "edit_file", map[string]any{"path": "src/x.cpp"}, true, "改文件自动放行"},
		{"edit-git", permissionEdit, "write_file", map[string]any{"path": ".git/config"}, false, ".git 仍 ask"},
		{"edit-run", permissionEdit, "run_command", map[string]any{"command": "git status"}, false, "edit 不放行命令"},
		{"edit-read", permissionEdit, "read_file", map[string]any{"path": "a.txt"}, false, "读工具本来就不在门内（走 allow-tools）"},
		{"ask-write", permissionAsk, "write_file", map[string]any{"path": "a.txt"}, false, "ask 档逐次确认"},
	}
	for _, tc := range cases {
		s := &session{allowTools: map[string]bool{}, permissionMode: tc.mode, cwd: t.TempDir()}
		got, _ := s.skipAskReason(call(tc.tool, tc.args), tc.args)
		if got != tc.want {
			t.Errorf("%s: skipAskReason=%v，期望 %v（%s）", tc.name, got, tc.want, tc.label)
		}
	}
}

// TestHandleModeSwitch_Ack：直接驱动 handler，读它发出的确认。
func TestHandleModeSwitch_Ack(t *testing.T) {
	cases := []struct {
		name    string
		msg     wire.GuiMsg
		arrived wire.State
		wantOK  bool
		wantMod string
		wantMsg bool // 是否必须带 message
	}{
		{"adopt-edit", wire.GuiMsg{ID: "pm1", Mode: "edit"}, wire.StateIdle, true, permissionEdit, false},
		{"back-to-ask", wire.GuiMsg{ID: "pm2", Mode: "ask"}, wire.StateIdle, true, permissionAsk, false},
		{"running-refused", wire.GuiMsg{ID: "pm3", Mode: "edit"}, wire.StateRunning, false, permissionAsk, true},
		{"unknown-value", wire.GuiMsg{ID: "pm4", Mode: "yolo"}, wire.StateIdle, false, permissionAsk, true},
		{"missing-id", wire.GuiMsg{Mode: "edit"}, wire.StateIdle, false, permissionAsk, true},
	}
	for _, tc := range cases {
		s, col, _, _ := newTestSession(t, "http://127.0.0.1:0", "", "")
		s.permissionMode = permissionAsk
		s.handleModeSwitch(tc.msg, tc.arrived)
		var ack map[string]any
		for _, line := range col.all() {
			var m map[string]any
			if json.Unmarshal([]byte(line), &m) == nil && m["t"] == "mode" {
				ack = m
			}
		}
		if ack == nil {
			t.Fatalf("%s: 没有发出 mode 确认；收到 %v", tc.name, col.all())
		}
		if got := ack["ok"]; got != tc.wantOK {
			t.Errorf("%s: ok=%v，期望 %v", tc.name, got, tc.wantOK)
		}
		if got := ack["mode"]; got != tc.wantMod {
			t.Errorf("%s: 回报档位=%v，期望 %v（失败必须回当前生效档）", tc.name, got, tc.wantMod)
		}
		msg, _ := ack["message"].(string)
		if tc.wantMsg && strings.TrimSpace(msg) == "" {
			t.Errorf("%s: ok:false 必须带非空 message（I15）", tc.name)
		}
		if !tc.wantMsg && msg != "" {
			t.Errorf("%s: 成功确认不应带 message，got %q", tc.name, msg)
		}
		if s.permissionMode != tc.wantMod {
			t.Errorf("%s: 会话档位=%q，期望 %q", tc.name, s.permissionMode, tc.wantMod)
		}
	}
}

// TestLoopE2E_PermissionEditWrites：整条链 —— 切换档位 → 写文件 → 无 ask → 文件真的落盘。
// 对照臂（ask 档）同命令必须出 1 次 ask。
func TestLoopE2E_PermissionEditWrites(t *testing.T) {
	run := func(t *testing.T, mode string) ([]map[string]any, string) {
		t.Helper()
		var recorded [][]byte
		scripts := []sseScript{
			{chunks: []string{deltaChunk("", "", `[{"index":0,"id":"call-w","function":{"name":"write_file","arguments":"{\"path\":\"out.txt\",\"content\":\"hello-mode\"}"}}]`)}},
			{chunks: []string{deltaChunk("写好了。", "", "")}},
		}
		srv := newScriptedServer(t, "test-key-123", scripts, &recorded)
		defer srv.Close()

		s, col, lines, stc := newTestSession(t, srv.URL, "", "")
		s.permissionMode = mode
		done := runSession(s)
		sendLine(lines, stc, `{"t":"hello","seq":0,"protocol":7,"gui":"test"}`)
		waitFor(t, col, "hello", func(m map[string]any) bool { return m["t"] == "hello" })
		sendLine(lines, stc, `{"t":"prompt","seq":1,"client_id":"p1","text":"写个文件"}`)

		byeSeq := 2
		if mode == permissionAsk {
			ask := waitFor(t, col, "ask", func(m map[string]any) bool { return m["t"] == "ask" })
			sendLine(lines, stc, fmt.Sprintf(`{"t":"answer","seq":2,"id":%s,"choice":"allow"}`, mustJSON(ask["id"].(string))))
			byeSeq = 3
		}
		waitFor(t, col, "state idle", func(m map[string]any) bool {
			return m["t"] == "state" && m["value"] == "idle"
		})
		sendLine(lines, stc, fmt.Sprintf(`{"t":"bye","seq":%d}`, byeSeq))
		select {
		case <-done:
		case <-time.After(20 * time.Second):
			t.Fatal("会话未在 20s 内结束")
		}
		wd, _ := os.Getwd()
		body, _ := os.ReadFile(filepath.Join(wd, "out.txt"))
		return parseAll(t, col), string(body)
	}

	editMsgs, editBody := run(t, permissionEdit)
	asks := 0
	for _, m := range editMsgs {
		if m["t"] == "ask" {
			asks++
		}
	}
	if asks != 0 {
		t.Fatalf("edit 档写文件不应 ask，got %d 次", asks)
	}
	if editBody != "hello-mode" {
		t.Fatalf("edit 档必须真的写盘，got %q", editBody)
	}

	askMsgs, askBody := run(t, permissionAsk)
	asks = 0
	for _, m := range askMsgs {
		if m["t"] == "ask" {
			asks++
		}
	}
	if asks != 1 {
		t.Fatalf("ask 档同一条写必须确认 1 次，got %d 次", asks)
	}
	if askBody != "hello-mode" {
		t.Fatalf("ask 档批准后也必须真的写盘，got %q", askBody)
	}
}

func TestIsDestructiveCommand(t *testing.T) {
	destructive := []struct {
		cmd  string
		note string
	}{
		{"", "空命令"},
		{"rm -rf build", "rm"},
		{"rmdir /s /q out", "rmdir"},
		{"del /f foo.txt", "del"},
		{"Remove-Item -Recurse tmp", "PowerShell Remove-Item"},
		{"ri tmp", "PowerShell ri 别名"},
		{"Clear-Content data.txt", "Clear-Content"},
		{"format C:", "format"},
		{"taskkill /f /im foo.exe", "taskkill"},
		{"Stop-Process -Name foo", "Stop-Process"},
		{"icacls a.txt /grant everyone:F", "icacls"},
		{"git clean -fd", "git clean"},
		{"git --no-pager push origin main", "git 全局选项绕过 push"},
		{"git -c color.ui=false reset --hard", "git -c 全局选项绕过 reset"},
		{"git config core.hooksPath .hooks", "git config 写 .git/config"},
		{"git -c core.hooksPath=.hooks status", "git -c 注入 hooksPath"},
		{"git -ccore.fsmonitor=evil.exe status", "git -c 紧凑形态注入配置"},
		{"git --config-env=core.hooksPath=EV status", "git --config-env 注入配置"},
		{`forfiles /p . /c "cmd /c del @path"`, "forfiles /c 执行任意子命令"},
		{"git reset --hard HEAD~1", "git reset"},
		{"git push origin main", "git push"},
		{"git rebase main", "git rebase"},
		{"git restore .", "git restore"},
		{"git checkout -- a.txt", "git checkout --"},
		{"git branch -D feat", "git branch -D"},
		{"git tag -d v0.1.0", "git tag -d"},
		{"git stash drop", "git stash drop"},
		{"git gc --prune=now", "git gc --prune"},
		{"find . -name '*.tmp' -delete", "find -delete"},
		{"robocopy a b /mir", "robocopy /mir"},
		{"reg delete HKCU\\Software\\Test", "reg delete"},
		{"cat ../secret.txt", "父目录越界"},
		{`type ..\secret.txt`, "Windows 父目录越界"},
		{`type C:\Windows\win.ini`, "盘符绝对路径"},
		{`dir \\server\share`, "UNC 路径"},
		{"ls ~/.ssh", "家目录越界"},
		{"echo $env:APPDATA", "环境变量外部路径"},
		{"cat .git/config", ".git 路径"},
		{"cat .git./HEAD", "Windows 尾点 .git"},
		{"pwsh -enc AAA", "编码混淆"},
		{"iex (cat a.ps1)", "Invoke-Expression"},
		{"sudo apt update", "提权"},
		{"python -c \"import os; os.remove('a')\"", "脚本内嵌删除"},
		{`cmd /c "del a.txt"`, "嵌套 cmd /c 删除"},
		{`pwsh -Command "rm -rf tmp"`, "嵌套 pwsh -Command 删除"},
		{"go test ./... && rm -rf tmp", "链式后半段破坏"},
	}
	for _, tc := range destructive {
		bad, why := isDestructiveCommand(tc.cmd)
		if !bad {
			t.Errorf("%q（%s）: 期望判为破坏性/越界命令，实际放行", tc.cmd, tc.note)
		} else if why == "" {
			t.Errorf("%q: 拒绝理由不应为空", tc.cmd)
		}
	}

	safe := []struct {
		cmd  string
		note string
	}{
		{"go test ./...", "常规 go test"},
		{"go build -o bin/ecdi-core.exe ./cmd/ecdi-core", "常规 go build"},
		{"cmake --build gui/build", "常规 cmake 构建"},
		{"python tools/regress.py", "常规 python 脚本"},
		{"git status -sb", "git status"},
		{"git -C core status", "git -C 切换子目录（大写 -C 非 -c）"},
		{"git diff --stat", "git diff"},
		{"git log -n 10 --oneline", "git log"},
		{"git commit -m \"feat: ok\"", "git commit"},
		{"go test ./... | findstr PASS", "无害管道"},
		{`cmd /c "echo ok"`, "无害嵌套 cmd"},
	}
	for _, tc := range safe {
		if bad, why := isDestructiveCommand(tc.cmd); bad {
			t.Errorf("%q（%s）: 不应误判为破坏性命令，got reason=%q", tc.cmd, tc.note, why)
		}
	}
}

func TestPlanMode_ToolDefsAndRuntimeBlock(t *testing.T) {
	s, col, _, _ := newTestSession(t, "http://127.0.0.1:0", "", "")
	s.permissionMode = permissionPlan
	s.allowTools["write_file"] = true
	s.allowTools["run_command"] = true
	s.autoReadOnlyCmds = true

	defs := s.toolDefs()
	for _, d := range defs {
		if isPlanBlockedTool(d.Name) {
			t.Fatalf("plan 档 toolDefs() 不得暴露 %s", d.Name)
		}
	}
	hasRead := false
	hasReadImg := false
	hasTodo := false
	hasWebFetch := false
	for _, d := range defs {
		if d.Name == "read_file" {
			hasRead = true
		}
		if d.Name == "read_image" {
			hasReadImg = true
		}
		if d.Name == "todo_write" {
			hasTodo = true
		}
		if d.Name == "web_fetch" {
			hasWebFetch = true
		}
	}
	if !hasRead || !hasReadImg || !hasTodo || !hasWebFetch {
		t.Fatalf("plan 档应保留 read_file / read_image / todo_write / web_fetch（hasRead=%v, hasReadImg=%v, hasTodo=%v, hasWebFetch=%v）", hasRead, hasReadImg, hasTodo, hasWebFetch)
	}
	for _, mode := range []string{permissionPlan, permissionEdit, permissionAuto} {
		s.permissionMode = mode
		if skip, _ := s.skipAskReason(aggregatedCall{ID: "c-wf", Name: "web_fetch"}, map[string]any{"url": "https://example.com"}); skip {
			t.Fatalf("permission=%s 下 web_fetch 仍必须过 ask 门", mode)
		}
	}
	s.permissionMode = permissionPlan

	// 运行期兜底：即使模型硬调被禁工具，也必须不发 ask、不执行、直接拦截
	answerCh := make(chan wire.GuiMsg, 1)
	s.runToolCall(t.Context(), aggregatedCall{
		ID:        "call-plan-block",
		Name:      "write_file",
		Arguments: `{"path":"blocked.txt","content":"should-not-write"}`,
	}, answerCh)

	wd, _ := os.Getwd()
	if _, err := os.Stat(filepath.Join(wd, "blocked.txt")); err == nil {
		t.Fatal("plan 档拦截下不得写盘")
	}
	msgs := parseAll(t, col)
	sawResult := false
	sawEnd := false
	for _, m := range msgs {
		if m["t"] == "ask" {
			t.Fatal("plan 档硬拒不得弹 ask")
		}
		if m["t"] == "block_end" && m["summary"] == "规划模式拦截" && m["ok"] == false {
			sawEnd = true
		}
		if m["t"] == "delta" {
			if txt, _ := m["text"].(string); strings.Contains(txt, "只读规划模式（plan）") {
				sawResult = true
			}
		}
	}
	if !sawResult || !sawEnd {
		t.Fatalf("plan 档拦截应产出明确说明与 summary=规划模式拦截（sawResult=%v, sawEnd=%v）", sawResult, sawEnd)
	}
}

func TestAutoMode_SandboxAndDestructiveGate(t *testing.T) {
	origCfg := getSandboxConfig()
	origErr := getSandboxProbeErr()
	t.Cleanup(func() {
		setSandboxConfig(origCfg)
		setSandboxProbeErr(origErr)
	})

	// 1. L1 正常就绪：常规命令与工作区写放行；.git/ 写、破坏命令、越界 cwd、MCP 回 ask
	setSandboxConfig(SandboxConfig{Enabled: true, MemoryLimitMB: 1024, MaxProcesses: 32, DropPrivileges: true})
	setSandboxProbeErr(nil)

	root := t.TempDir()
	s := &session{allowTools: map[string]bool{}, permissionMode: permissionAuto, cwd: root}
	cases := []struct {
		name string
		tool string
		args map[string]any
		want bool
	}{
		{"auto-write", "write_file", map[string]any{"path": "a.txt"}, true},
		{"auto-git-write", "write_file", map[string]any{"path": ".git/config"}, false},
		{"auto-safe-cmd", "run_command", map[string]any{"command": "go test ./..."}, true},
		{"auto-rm-cmd", "run_command", map[string]any{"command": "rm -rf build"}, false},
		{"auto-escape-cwd", "run_command", map[string]any{"command": "echo hi", "cwd": "../outside"}, false},
		{"auto-mcp", "mcp__srv__tool", map[string]any{"x": "1"}, false},
	}
	for _, tc := range cases {
		got, _ := s.skipAskReason(aggregatedCall{Name: tc.tool}, tc.args)
		if got != tc.want {
			t.Errorf("%s: skipAskReason=%v，期望 %v", tc.name, got, tc.want)
		}
	}

	// 2. L1 关闭或自检失败：run_command 回 ask，且 handleModeSwitch("auto") 拒绝
	setSandboxConfig(SandboxConfig{Enabled: false})
	if got, _ := s.skipAskReason(aggregatedCall{Name: "run_command"}, map[string]any{"command": "go test ./..."}); got {
		t.Fatal("--sandbox=false 时 auto 不得放行 run_command")
	}

	sess, col, _, _ := newTestSession(t, "http://127.0.0.1:0", "", "")
	sess.permissionMode = permissionAsk
	sess.handleModeSwitch(wire.GuiMsg{ID: "pm-auto-fail", Mode: permissionAuto}, wire.StateIdle)
	msgs := parseAll(t, col)
	last := msgs[len(msgs)-1]
	if last["t"] != "mode" || last["ok"] != false || last["mode"] != permissionAsk {
		t.Fatalf("L1 关闭时切 auto 必须回 ok:false 并保留 ask，got %v", last)
	}

	// 3. L1 启用但自检失败：同样拒绝切入 auto
	setSandboxConfig(SandboxConfig{Enabled: true})
	setSandboxProbeErr(fmt.Errorf("nested job denied"))
	sess.handleModeSwitch(wire.GuiMsg{ID: "pm-auto-probe-fail", Mode: permissionAuto}, wire.StateIdle)
	msgs = parseAll(t, col)
	last = msgs[len(msgs)-1]
	if last["t"] != "mode" || last["ok"] != false || last["mode"] != permissionAsk {
		t.Fatalf("L1 自检失败时切 auto 必须回 ok:false 并保留 ask，got %v", last)
	}
}
