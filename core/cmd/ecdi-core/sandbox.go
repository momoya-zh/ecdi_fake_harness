package main

import (
	"context"
	"fmt"
	"strings"
	"sync"
	"time"
)

// SandboxConfig 存储 run_command 的 L1 沙盒配置。
type SandboxConfig struct {
	Enabled        bool   // 是否启用 L1 沙盒（默认 true）
	MemoryLimitMB  int    // 单个命令作业内存限制（MB，默认 1024；≤0 = 关闭内存上限）
	MaxProcesses   int    // 单个命令作业最大并发进程数（默认 32，防 fork 炸弹；≤0 = 回落默认 32，并非无上限）
	DropPrivileges bool   // 是否剥离管理与调试等高危特权（默认 true）
	Shell          string // run_command 用的 shell：""/"auto" | "pwsh" | "powershell" | "cmd" | "sh"
}

func normalizeShellMode(raw string) (string, error) {
	switch strings.ToLower(strings.TrimSpace(raw)) {
	case "", "auto":
		return "auto", nil
	case "pwsh":
		return "pwsh", nil
	case "powershell":
		return "powershell", nil
	case "cmd":
		return "cmd", nil
	case "sh":
		return "sh", nil
	default:
		return "", fmt.Errorf("无效的 --shell 值 %q（允许：auto | pwsh | powershell | cmd）", raw)
	}
}

// defaultSandboxConfig 返回出厂配置。
func defaultSandboxConfig() SandboxConfig {
	return SandboxConfig{
		Enabled:        true,
		MemoryLimitMB:  1024,
		MaxProcesses:   32,
		DropPrivileges: true,
	}
}

// sandboxWaitDelay：超时/取消后，Wait 等待 I/O 收尾的上限。
const sandboxWaitDelay = 3 * time.Second

// effectiveMaxProcesses：作业里的 ActiveProcessLimit 必须 >0 才有意义，
// 配置为 0/负数时落到出厂值（与 sandbox_windows.go 的兜底保持同一数字）。
func (cfg SandboxConfig) effectiveMaxProcesses() int {
	if cfg.MaxProcesses > 0 {
		return cfg.MaxProcesses
	}
	return 32
}

var (
	sandboxMu           sync.RWMutex
	activeSandboxConfig = defaultSandboxConfig()
	sandboxProbeErr     error
)

func setSandboxConfig(cfg SandboxConfig) {
	sandboxMu.Lock()
	defer sandboxMu.Unlock()
	activeSandboxConfig = cfg
}

func getSandboxConfig() SandboxConfig {
	sandboxMu.RLock()
	defer sandboxMu.RUnlock()
	return activeSandboxConfig
}

// ── 启动期自检（2026-11-21）──────────────────────────────────────

// sandboxSelfCheck：用**同一条**沙盒路径跑一条无副作用命令，把"沙盒起不来"这件事
// 在启动期问出来。
//
// ★★ 为什么必须有（病历）：进程若已在一个**带 UI 限制**的 Job Object 里（容器 / CI /
// 受限会话，以及最讽刺的一种——用 run_command 跑本仓 `go test`，测试自己在第二层
// 再建 L1 作业），run_command 与全部后台作业会**全线**失败，而用户只拿到一句
// go-win32 的英文原文。fail-closed 本身是对的，**静默 fail-closed 不是**——这正是
// 本仓在「截断必须显式标注」上反复强调的同一条纪律，到了沙盒这里漏了。
// 自检不改变任何行为，只负责把话说出来（错误在 hello 之后以 system 块呈现，
// 与 MCP 启动失败的处置同族）。
// ★ `--sandbox=false` 不检：没有可检的东西，且那是运行者的显式选择。
func sandboxSelfCheck(cfg SandboxConfig) error {
	if !cfg.Enabled {
		return nil
	}
	// ★ 用**最便宜**的 shell 自检（Windows: cmd；POSIX: sh）。要验的是
	//   受限令牌 / Job Object / 挂起-挂接-恢复这条链，与 shell 无关；用 pwsh
	//   实测会让每次启动多约 1.9s（3.50s vs 1.57s），而它对"嵌套被拒"毫无影响。
	cfg.Shell = probeShellMode()
	res := runCommandInSandbox(context.Background(), "echo ecdi-sandbox-selfcheck", "", 20, cfg)
	if res.OK {
		return nil
	}
	return fmt.Errorf("%s", firstLine(res.Output))
}

func setSandboxProbeErr(err error) {
	sandboxMu.Lock()
	defer sandboxMu.Unlock()
	sandboxProbeErr = err
}

func getSandboxProbeErr() error {
	sandboxMu.RLock()
	defer sandboxMu.RUnlock()
	return sandboxProbeErr
}

// sandboxNote 返回 ask 提案卡里展示给用户看的沙盒状态。
//
// ★ 必须**两行**：提案卡的提案行是定高 mono Label、`SetWordWrap(false)`、
// 行宽约 688px（gui/src/AppTranscript.cpp AppendProposalLines / AppHud.cpp
// wrapW）。1024MB 默认配置的完整说明约 1000px，单行会被右侧裁掉 1/3——
// 用户在批准前恰恰看不到"特权/密钥/超时"那半句。GUI 侧按 `\n` 逐行建行。
//
// 第一行 = 平台实际提供的边界（见各平台 platformSandboxNote），
// 第二行 = 所有平台都成立的"密钥剔除 + 超时"。
func (cfg SandboxConfig) sandboxNote(timeoutSeconds int) string {
	if !cfg.Enabled {
		return "【警告】L1 沙盒已禁用：命令以宿主完整权限直接执行\n" +
			envTimeoutNote(timeoutSeconds)
	}
	return cfg.platformSandboxNote() + "\n" + envTimeoutNote(timeoutSeconds)
}

func envTimeoutNote(timeoutSeconds int) string {
	return fmt.Sprintf("密钥环境变量（ECDI_CORE_KEY / ECDI_PROVIDER_*_KEY）已剔除；超时 %d 秒强制终止", timeoutSeconds)
}

// sandboxBackgroundNote：后台作业的 note（同样两行；第二行换作业预算）。
// ★ 两行是 GUI 侧定高 Label 的硬约束（不折行，单行 ~1000px 会被裁）。
func (cfg SandboxConfig) sandboxBackgroundNote() string {
	tail := fmt.Sprintf("密钥环境变量（ECDI_CORE_KEY / ECDI_PROVIDER_*_KEY）已剔除；后台作业不阻塞本轮，最长 %d 分钟",
		int(jobMaxAge.Minutes()))
	if !cfg.Enabled {
		return "【警告】L1 沙盒已禁用：命令以宿主完整权限直接执行\n" + tail
	}
	return cfg.platformSandboxNote() + "\n" + tail
}
