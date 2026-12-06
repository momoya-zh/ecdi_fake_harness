package main

// readonly.go —— 只读命令自动放行（`--allow-readonly-commands`，2026-12-05）。
//
// 【为什么需要】工具面已有 `list_dir` / `read_file` / `grep`，缺的只有「看仓库状态」：
//   `git status` / `log` / `ls-files` / `rev-parse` 是纯读取，但每次都要用户在弹窗里点允许，
//   长任务里摩擦极大。
//
// 【它是什么 / 不是什么】
//   ★ 它是**便利过滤**（跳过一次人工确认），**不是安全边界**——与 ask 门同一句话：
//     ask 是「合作性契约、非安全边界」（PROTOCOL §3.6）。真正的边界仍是
//     `resolveInWorkspace` + L1 沙箱，本开关不改这两者任何一行。
//   ★ 它挡不住运行者自己 git 配置里的 helper（`diff.external` / `core.fsmonitor` 等）——
//     那些属于「用户自己的配置」，本层不做承诺，也不假装做了。
//
// 【语法：正匹配 + fail-closed】
//   只有**整条命令**都命中白名单才放行；任何解析不出来的形态一律回到 ask。
//   判据刻意写成「先拒危险字符 → 切词 → 程序/子命令白名单 → 选项禁区」，
//   因为 run_command 交给 shell 执行、core 拿不到真实 argv：宁可少放，不可猜。
//
// 【v1 白名单只有 git 的四个只读子命令】status / rev-parse / ls-files / log。
//   - 不放 `diff` / `show`：`diff.external` / `textconv` 可由配置拉起外部程序；
//   - 不放 `dir` / `type` / `where`：三种 shell 方言语义不同（pwsh 的 `where` 是
//     `Where-Object`），且 `list_dir` / `read_file` 已覆盖；
//   - 不放 `go` / `python` / `npm`：写缓存即写盘。

import (
	"fmt"
	"regexp"
	"strings"
)

// forbiddenCommandChars = shell 元字符与转义/引用字符。
// 引号也拒：v1 不接受带引号参数，换取「切词无歧义」。
const forbiddenCommandChars = ";|&<>()$%^`!{}[]*?~\"'\r\n"

// gitReadOnlySubs = v1 允许的 git 子命令（只读、不写盘、不拉起外部程序）。
var gitReadOnlySubs = map[string]bool{
	"status":    true,
	"rev-parse": true,
	"ls-files":  true,
	"log":       true,
}

// forbiddenGitOptPrefixes = 子命令级禁区：任何以这些前缀开头的参数都拒绝。
//   - `-p` / `--patch`：走 diff 引擎（可能命中 `diff.external` / `textconv`）；
//   - `--output`：把输出写进文件；
//   - `--no-index`：读写工作区外的任意路径；
//   - 其余（`--git-dir` 等）是全局选项，按语法本到不了这里，列出只为纵深防御。
var forbiddenGitOptPrefixes = []string{
	"-p", "-u", "--patch", "--output", "--ext-diff", "--textconv", "--no-index",
	"--paginate", "--git-dir", "--work-tree", "--exec-path", "--upload-pack",
	"--receive-pack",
}

// programNameRE：程序名只认裸名字（字母开头），路径形态一律拒绝。
var programNameRE = regexp.MustCompile(`^[A-Za-z][A-Za-z0-9_.-]*$`)

// classifyReadOnlyCommand：判定一条 run_command 字符串是否**确定只读**。
// 返回（是否放行, 理由）；理由只用于 stderr 记账，不参与判定。
//
// ★ 调用方必须在命令为空、参数缺失等一切异常形态下**回到 ask**——本函数只会
// 在「确定的正确形态」上返回 true，其余全部 false。
func classifyReadOnlyCommand(command string) (bool, string) {
	cmd := strings.TrimSpace(command)
	if cmd == "" {
		return false, "empty"
	}
	if i := strings.IndexAny(cmd, forbiddenCommandChars); i >= 0 {
		return false, fmt.Sprintf("shell-metachar %q", cmd[i])
	}
	fields := strings.Fields(cmd)
	if len(fields) < 2 {
		return false, "no-subcommand"
	}
	if !programNameRE.MatchString(fields[0]) {
		return false, "program-shape"
	}
	prog := strings.TrimSuffix(strings.ToLower(fields[0]), ".exe")
	if prog != "git" {
		return false, "program-not-allowlisted"
	}
	sub := fields[1]
	if !gitReadOnlySubs[sub] {
		return false, "subcommand-not-allowlisted"
	}
	for _, arg := range fields[2:] {
		for _, bad := range forbiddenGitOptPrefixes {
			if strings.HasPrefix(arg, bad) {
				return false, "forbidden-option " + bad
			}
		}
	}
	return true, "git " + sub
}
