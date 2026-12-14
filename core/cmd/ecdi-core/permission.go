package main

// permission.go —— 权限模式（协议 v7 §3.15）：档位常量、路径保护与判定。
//
// ★ 四档语义的边界（契约写在 PROTOCOL §3.15，实现纪律写在这里）：
//   plan = 只读规划：裁表并硬拒 write_file / edit_file / run_command / MCP；
//   ask  = v6 行为：write_file / edit_file / run_command 逐次过 ask 门；
//   edit = **只**放行 write_file / edit_file（工作区内、且不在任何 `.git/` 段下）；
//          run_command、MCP、其它工具仍逐次过门；
//   auto = 写工具同 edit（.git/ 除外）+ 常规 run_command（要求 L1 沙盒就绪 +
//          工作区 cwd + 非删除/破坏性/越界命令）；MCP、web_fetch 与破坏性命令仍逐次过门。
//
// ★ 为什么 `.git/` 单独排除：它可被写成可执行代码（hooks / config），
//   不属于「改源码」这次授权覆盖的范围；宁可多问一次。
//
// ★ 诚实边界：档位与 `isDestructiveCommand` 词法护栏是**便利过滤 / 合作性防线**，
//   真正的 OS 隔离边界仍是 `resolveInWorkspace` + L1 沙盒（`auto` 强绑 L1，
//   沙盒未启用或自检失败时 fail-closed 拒绝启用/切入 `auto`）。

import (
	"fmt"
	"path/filepath"
	"regexp"
	"strings"
)

const (
	permissionPlan = "plan"
	permissionAsk  = "ask"
	permissionEdit = "edit"
	permissionAuto = "auto"
)

// validPermissionMode：v7 定义四档。未知值必须被拒绝（回 ok:false），
// 不得断流、不得拒连——未来加档时旧 GUI 还能活。
func validPermissionMode(v string) bool {
	return v == permissionPlan || v == permissionAsk || v == permissionEdit || v == permissionAuto
}

// isPlanBlockedTool：plan 档禁止的写/命令/外部 MCP 工具。
func isPlanBlockedTool(name string) bool {
	return name == "write_file" || name == "edit_file" || name == "run_command" || strings.HasPrefix(name, "mcp__")
}

// autoSandboxReady：auto 档的 L1 沙盒硬前置（fail-closed）。
func autoSandboxReady() (bool, string) {
	if !getSandboxConfig().Enabled {
		return false, "auto 模式要求启用 L1 沙盒（--sandbox=false 下禁止自动放行命令）"
	}
	if err := getSandboxProbeErr(); err != nil {
		return false, fmt.Sprintf("auto 模式要求 L1 沙盒自检通过：%v", err)
	}
	return true, ""
}

// hasProtectedGitSegment：相对路径中是否含 `.git` 段（Windows 忽略大小写与尾随点/空格）。
// 若相对路径计算失败或逃出根，按受保护处理（fail-closed）。
func hasProtectedGitSegment(base, target string) bool {
	rel, err := filepath.Rel(filepath.Clean(base), filepath.Clean(target))
	if err != nil {
		return true
	}
	if rel == ".." || strings.HasPrefix(filepath.ToSlash(rel), "../") {
		return true
	}
	for _, seg := range strings.Split(filepath.ToSlash(rel), "/") {
		trimmed := strings.TrimRight(seg, ". ")
		if strings.EqualFold(trimmed, ".git") {
			return true
		}
	}
	return false
}

// isProtectedWritePath：目标路径是否落在工作区的 `.git/` 下（逻辑路径 + 真实路径双重判定）。
// ★ 解析失败 / 越界一律返回 true：edit/auto 档是**减少确认**，不是新增授权面，
//   任何"说不清在哪"的路径都按受保护处理（回到 ask 门）。
func isProtectedWritePath(root, p string) bool {
	if strings.TrimSpace(p) == "" {
		return true
	}
	abs, err := resolveInWorkspace(root, p)
	if err != nil {
		return true
	}
	if hasProtectedGitSegment(root, abs) {
		return true
	}
	realRoot := realPathWithin(filepath.Clean(root))
	realAbs := realPathWithin(abs)
	if realRoot != "" && realAbs != "" && hasProtectedGitSegment(realRoot, realAbs) {
		return true
	}
	return false
}

var driveAbsPathRE = regexp.MustCompile(`(?i)(?:^|[\s"'=;(])[a-z]:[/\\]`)

var destructiveHeadCmds = map[string]bool{
	"rm": true, "rmdir": true, "unlink": true, "shred": true, "srm": true,
	"del": true, "erase": true, "rd": true,
	"remove-item": true, "ri": true, "clear-content": true, "clc": true,
	"clear-item": true, "cli": true,
	"format": true, "diskpart": true, "mkfs": true, "fdisk": true, "dd": true,
	"shutdown": true, "reboot": true, "restart-computer": true, "stop-computer": true,
	"taskkill": true, "stop-process": true, "kill": true, "pkill": true, "killall": true,
	"icacls": true, "takeown": true, "set-acl": true, "chmod": true, "chown": true,
	"attrib": true, "remove-service": true,
}

// hasDotGitToken：命令中是否显式引用 `.git` 路径段（忽略大小写及 Windows 尾点/尾空格）。
func hasDotGitToken(raw string) bool {
	for _, tok := range strings.Fields(raw) {
		clean := strings.Trim(tok, "\"'`(),;")
		for _, seg := range strings.FieldsFunc(clean, func(r rune) bool { return r == '/' || r == '\\' }) {
			if strings.EqualFold(strings.TrimRight(seg, ". "), ".git") {
				return true
			}
		}
	}
	return false
}

// splitShellSegments：按常见 shell 连接符/换行拆成命令段（引号内不拆）。
func splitShellSegments(cmd string) []string {
	var segs []string
	var cur strings.Builder
	var quote byte
	for i := 0; i < len(cmd); i++ {
		ch := cmd[i]
		if quote != 0 {
			if ch == quote {
				quote = 0
			}
			cur.WriteByte(ch)
			continue
		}
		if ch == '\'' || ch == '"' {
			quote = ch
			cur.WriteByte(ch)
			continue
		}
		if ch == ';' || ch == '|' || ch == '\r' || ch == '\n' {
			if s := strings.TrimSpace(cur.String()); s != "" {
				segs = append(segs, s)
			}
			cur.Reset()
			if ch == '|' && i+1 < len(cmd) && cmd[i+1] == '|' {
				i++
			}
			continue
		}
		if ch == '&' && i+1 < len(cmd) && cmd[i+1] == '&' {
			if s := strings.TrimSpace(cur.String()); s != "" {
				segs = append(segs, s)
			}
			cur.Reset()
			i++
			continue
		}
		cur.WriteByte(ch)
	}
	if s := strings.TrimSpace(cur.String()); s != "" {
		segs = append(segs, s)
	}
	return segs
}

func stripOuterQuotes(s string) string {
	s = strings.TrimSpace(s)
	if len(s) >= 2 {
		if (s[0] == '"' && s[len(s)-1] == '"') || (s[0] == '\'' && s[len(s)-1] == '\'') {
			return s[1 : len(s)-1]
		}
	}
	return s
}

func isDestructiveGitArgs(args []string) (bool, string) {
	// 跳过 git 子命令前的安全全局选项（如 --no-pager、-C <dir>）；
	// 遇到 -c / --config-env（可注入 hooksPath / fsmonitor / alias）及
	// --git-dir / --work-tree / --exec-path 等可越界选项直接判破坏性。
	i := 0
	for i < len(args) {
		a := args[i]
		al := strings.ToLower(a)
		if !strings.HasPrefix(a, "-") {
			break
		}
		if strings.HasPrefix(al, "--git-dir") || strings.HasPrefix(al, "--work-tree") ||
			strings.HasPrefix(al, "--exec-path") || strings.HasPrefix(al, "--upload-pack") ||
			strings.HasPrefix(al, "--receive-pack") {
			return true, "git " + al
		}
		// 注意：大小写敏感——小写 -c 注入配置（拦），大写 -C 切换目录（放）。
		if a == "-c" || strings.HasPrefix(a, "-c") {
			return true, "git -c"
		}
		if al == "--config-env" || strings.HasPrefix(al, "--config-env=") {
			return true, "git --config-env"
		}
		if a == "-C" {
			i += 2
			continue
		}
		i++
	}
	if i >= len(args) {
		return false, ""
	}
	args = args[i:]
	sub := strings.ToLower(args[0])
	switch sub {
	case "clean", "reset", "push", "rebase", "filter-branch", "restore", "config":
		return true, "git " + sub
	case "checkout":
		for _, a := range args[1:] {
			if a == "--" {
				return true, "git checkout --"
			}
		}
	case "branch":
		for _, a := range args[1:] {
			if a == "-D" {
				return true, "git branch -D"
			}
		}
	case "tag":
		for _, a := range args[1:] {
			if a == "-d" {
				return true, "git tag -d"
			}
		}
	case "stash":
		if len(args) > 1 {
			a1 := strings.ToLower(args[1])
			if a1 == "drop" || a1 == "clear" {
				return true, "git stash " + a1
			}
		}
	case "gc":
		for _, a := range args[1:] {
			if strings.HasPrefix(strings.ToLower(a), "--prune") {
				return true, "git gc --prune"
			}
		}
	}
	return false, ""
}

// isDestructiveCommand：auto 档下的破坏性/越界命令词法护栏（fail-closed）。
// 命中时返回 (true, reason)，调用方必须将该命令送回 ask 门。
func isDestructiveCommand(command string) (bool, string) {
	return isDestructiveCommandDepth(command, 0)
}

func isDestructiveCommandDepth(command string, depth int) (bool, string) {
	if depth > 3 {
		return true, "nested-shell-depth"
	}
	cmd := strings.TrimSpace(command)
	if cmd == "" {
		return true, "empty"
	}
	if hasDotGitToken(cmd) {
		return true, "protected-git-path"
	}

	lower := strings.ToLower(cmd)
	// 越界路径迹象
	if strings.Contains(cmd, "../") || strings.Contains(cmd, `..\`) {
		return true, "parent-traversal"
	}
	for _, tok := range strings.Fields(cmd) {
		if strings.Trim(tok, "\"'`(),;") == ".." {
			return true, "parent-traversal"
		}
	}
	if driveAbsPathRE.MatchString(cmd) || strings.Contains(cmd, `\\`) {
		return true, "outside-absolute-or-unc-path"
	}
	for _, pat := range []string{
		"~/", `~\`, "$home", "%userprofile%", "%appdata%",
		"$env:userprofile", "$env:appdata", "$env:temp",
	} {
		if strings.Contains(lower, pat) {
			return true, "external-home-or-env-path"
		}
	}

	// 提权 / 混淆 / 内嵌脚本删除
	for _, pat := range []string{
		"invoke-expression", "-encodedcommand", "-verb runas",
		"os.remove", "os.unlink", "shutil.rmtree", "unlinksync",
		"rmsync", "rmdirsync", "fs.rm", "remove-item", ".delete(",
	} {
		if strings.Contains(lower, pat) {
			return true, "script-or-obfuscated-delete"
		}
	}
	for _, tok := range strings.Fields(lower) {
		t := strings.Trim(tok, "\"'`(),;")
		if t == "iex" || t == "-enc" || t == "sudo" || t == "runas" {
			return true, "escalation-or-obfuscation"
		}
	}

	segs := splitShellSegments(cmd)
	if len(segs) == 0 {
		return true, "empty-segments"
	}
	for _, seg := range segs {
		fields := strings.Fields(seg)
		if len(fields) == 0 {
			continue
		}
		head := strings.TrimSuffix(strings.ToLower(filepath.Base(strings.Trim(fields[0], "\"'"))), ".exe")
		if destructiveHeadCmds[head] {
			return true, "destructive-cmd:" + head
		}
		// 嵌套壳剥离递归
		if (head == "cmd" || head == "pwsh" || head == "powershell" || head == "sh" || head == "bash") && len(fields) >= 2 {
			flagIdx := 1
			for flagIdx < len(fields) {
				f := strings.ToLower(fields[flagIdx])
				if (head == "cmd" && (f == "/c" || f == "/k")) ||
					((head == "pwsh" || head == "powershell") && (f == "-c" || f == "-command")) ||
					((head == "sh" || head == "bash") && f == "-c") {
					pos := strings.Index(strings.ToLower(seg), f)
					if pos < 0 {
						return true, "nested-shell-unparsed"
					}
					inner := stripOuterQuotes(seg[pos+len(f):])
					if strings.TrimSpace(inner) == "" {
						return true, "nested-shell-empty"
					}
					if bad, why := isDestructiveCommandDepth(inner, depth+1); bad {
						return true, "nested:" + why
					}
					break
				}
				flagIdx++
			}
		}

		switch head {
		case "git":
			if bad, why := isDestructiveGitArgs(fields[1:]); bad {
				return true, why
			}
		case "find":
			for _, a := range fields[1:] {
				al := strings.ToLower(a)
				if al == "-delete" || al == "-exec" {
					return true, "find " + al
				}
			}
		case "forfiles":
			for _, a := range fields[1:] {
				al := strings.ToLower(a)
				if al == "/c" || al == "-c" || strings.HasPrefix(al, "/c:") || strings.HasPrefix(al, "-c:") {
					return true, "forfiles /c"
				}
			}
		case "robocopy":
			for _, a := range fields[1:] {
				al := strings.ToLower(a)
				if al == "/purge" || al == "/mir" {
					return true, "robocopy " + al
				}
			}
		case "reg", "sc":
			if len(fields) > 1 && strings.EqualFold(fields[1], "delete") {
				return true, head + " delete"
			}
		case "cipher":
			for _, a := range fields[1:] {
				if strings.HasPrefix(strings.ToLower(a), "/w") {
					return true, "cipher /w"
				}
			}
		case "net":
			if len(fields) > 1 {
				a1 := strings.ToLower(fields[1])
				if a1 == "user" || a1 == "localgroup" {
					return true, "net " + a1
				}
			}
		}
	}
	return false, ""
}
