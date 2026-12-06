package main

// permission.go —— 权限模式（协议 v7 §3.15）：档位常量、路径保护与判定。
//
// ★ 两档语义的边界（契约写在 PROTOCOL §3.15，实现纪律写在这里）：
//   ask  = v6 行为：write_file / edit_file / run_command 逐次过 ask 门；
//   edit = **只**放行 write_file / edit_file（工作区内、且不在任何 `.git/` 段下）；
//          run_command、MCP、其它工具仍逐次过门。
//
// ★ 为什么 `.git/` 单独排除：它可被写成可执行代码（hooks / config），
//   不属于「改源码」这次授权覆盖的范围；宁可多问一次。
//
// ★ 本档位是**便利档**，不是安全边界——真正的边界仍是 resolveInWorkspace
//   + L1 沙箱；它只决定「弹不弹窗」。

import (
	"path/filepath"
	"strings"
)

const (
	permissionAsk  = "ask"
	permissionEdit = "edit"
)

// validPermissionMode：v7 只有两档。未知值必须被拒绝（回 ok:false），
// 不得断流、不得拒连——未来加档时旧 GUI 还能活。
func validPermissionMode(v string) bool {
	return v == permissionAsk || v == permissionEdit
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
// ★ 解析失败 / 越界一律返回 true：edit 档是**减少确认**，不是新增授权面，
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
