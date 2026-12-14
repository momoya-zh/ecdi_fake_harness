//go:build windows

// sandbox_windows_test.go —— 只在 Windows 上跑的"承诺级"验证。
//
// 这两个案不是在测"命令能跑"，而是在测 note 里写给用户的两句话：
//
//	① 命令退出/作业关闭后，后台派生的孙进程必须一起死（KILL_ON_JOB_CLOSE）；
//	② 作业内存上限必须真的能拒绝超额分配（JOB_MEMORY）。
//
// 它们依赖 PowerShell（Windows 自带）与进程退出码，故用 GetExitCodeProcess
// 判活——不能用 OpenProcess 是否成功判，已终止的进程对象在句柄关闭前仍可打开。
package main

import (
	"bytes"
	"context"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"testing"
	"time"
	"unsafe"
)

func sandboxProbeAlive(pid int) bool {
	h, err := syscall.OpenProcess(0x1000, false, uint32(pid))
	if err != nil {
		return false
	}
	defer syscall.CloseHandle(h)
	var code uint32
	if err := syscall.GetExitCodeProcess(h, &code); err != nil {
		return false
	}
	return code == 259 // STILL_ACTIVE
}

// sandboxProbeErrDetail：把探针脚本自己写下的失败原因接进 Go 侧断言。
// ★ 为什么需要这一步：脚本内的启动失败发生在 ShellExecuteEx 层，默认只会变成
//   宿主的错误弹窗 + 一份空输出。于是在测试输出里「脚本根本没起来」与「起来了
//   但没被杀掉」长得一模一样——而后者正是这条用例要防的假绿。脚本把原因写进
//   bg.err，这里读出来附在断言后面，两种失败才分得开。
func sandboxProbeErrDetail(dir string) string {
	b, err := os.ReadFile(filepath.Join(dir, "bg.err"))
	if err != nil {
		return ""
	}
	return "；脚本报告：" + strings.TrimSpace(string(b))
}

func TestSandbox_BackgroundChildKilledOnJobClose(t *testing.T) {
	dir := t.TempDir()
	ps := filepath.Join(dir, "bg.ps1")
	// ★ 这两条属性必须显式钉住，别依赖宿主默认值：
	//   UseShellExecute=true：让孙进程**不继承** powershell 的 stdio 管道（ShellExecuteEx
	//     路径）。若为 false，孙进程会持有同一个管道写端，于是 Go 侧 cmd.Wait() 要等
	//     未读完的 I/O，sandboxWaitDelay 到点后报 `exec: WaitDelay expired before I/O
	//     complete`——用例变成假红。实测（沙箱内，每臂 8 轮）：true 8/8 通过；false 0/8；
	//     false + RedirectStandard* 0/8。PowerShell 5.1 默认 true，pwsh 7 默认 false，
	//     所以这里写死不随宿主漂移。
	//   ErrorDialog=false：ShellExecuteEx 层的失败否则只弹宿主对话框、输出为空，测试
	//     侧看不见原因（见 sandboxProbeErrDetail）。
	// ★ 脚本体保持**纯 ASCII**：PS 5.1 把无 BOM 的 .ps1 按本地 ANSI(GBK) 解码，UTF-8
	//   中文能否存活取决于字节边界（奇数尾巴会吞掉紧跟的 ASCII 引号 ⇒ ParserError），
	//   是掷骰子而不是「含中文就挂」。错误文本因此改用 WriteAllText + UTF8 无 BOM 写盘：
	//   5.1 的 Set-Content 写 ANSI，Go 读回来是乱码。
	script := "$ErrorActionPreference = 'Stop'\n" +
		"function Write-Err([string]$m) {\n" +
		"  if (-not $m) { $m = 'unknown' }\n" +
		"  [System.IO.File]::WriteAllText((Join-Path $PWD 'bg.err'), $m, (New-Object System.Text.UTF8Encoding($false)))\n" +
		"}\n" +
		"$psi = New-Object System.Diagnostics.ProcessStartInfo\n" +
		"$psi.FileName = 'cmd.exe'\n" +
		"$psi.Arguments = '/c ping -n 30 127.0.0.1 >nul'\n" +
		"$psi.UseShellExecute = $true\n" +
		"$psi.ErrorDialog = $false\n" +
		"try {\n" +
		"  $p = [System.Diagnostics.Process]::Start($psi)\n" +
		"} catch {\n" +
		"  $inner = ''\n" +
		"  if ($_.Exception.InnerException) { $inner = $_.Exception.InnerException.Message }\n" +
		"  Write-Err ('start failed, hresult=0x{0:X8}, type={1}, msg={2}; inner={3}' -f $_.Exception.HResult, $_.Exception.GetType().Name, $_.Exception.Message, $inner)\n" +
		"  exit 3\n" +
		"}\n" +
		"Start-Sleep -Milliseconds 300\n" +
		"if ($p.HasExited) {\n" +
		"  Write-Err ('child exited immediately, code=' + $p.ExitCode)\n" +
		"  exit 4\n" +
		"}\n" +
		"$p.Id | Set-Content -Path bg.pid\n"
	if err := os.WriteFile(ps, []byte(script), 0o644); err != nil {
		t.Fatal(err)
	}

	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	res := runCommandInSandbox(ctx,
		"powershell -NoProfile -ExecutionPolicy Bypass -File "+ps, dir, 20, defaultSandboxConfig())
	if !res.OK {
		t.Fatalf("启动后台子进程失败：%v%s", res.Output, sandboxProbeErrDetail(dir))
	}

	b, err := os.ReadFile(filepath.Join(dir, "bg.pid"))
	if err != nil {
		t.Fatalf("脚本未写出 pid：%v%s", err, sandboxProbeErrDetail(dir))
	}
	pid, err := strconv.Atoi(strings.TrimSpace(string(b)))
	if err != nil {
		t.Fatalf("pid 非法 %q：%v", b, err)
	}

	// 作业句柄在 runCommandInSandbox 返回时已关闭；给内核一点清理时间。
	deadline := time.Now().Add(3 * time.Second)
	for time.Now().Before(deadline) {
		if !sandboxProbeAlive(pid) {
			return
		}
		time.Sleep(50 * time.Millisecond)
	}
	t.Fatalf("后台孙进程 %d 在作业关闭后仍存活（KILL_ON_JOB_CLOSE 未生效）", pid)
}

func TestSandbox_MemoryLimitEnforced(t *testing.T) {
	dir := t.TempDir()
	ps := filepath.Join(dir, "mem.ps1")
	script := "$ErrorActionPreference = 'Stop'\n" +
		"$b = New-Object byte[] 536870912\n" +
		"Write-Output 'alloc-ok'\n"
	if err := os.WriteFile(ps, []byte(script), 0o644); err != nil {
		t.Fatal(err)
	}

	cfg := defaultSandboxConfig()
	cfg.MemoryLimitMB = 256
	ctx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
	defer cancel()
	res := runCommandInSandbox(ctx,
		"powershell -NoProfile -ExecutionPolicy Bypass -File "+ps, dir, 60, cfg)
	if res.OK {
		t.Fatalf("256MB 作业里分配 512MB 应当失败，但命令成功了：%s", res.Output)
	}
	if !strings.Contains(res.Output, "OutOfMemory") {
		t.Errorf("失败原因不是内存上限（缺 OutOfMemory）：%s", res.Output)
	}
}

// ── 引号保真 / 断链逃逸 / 嵌套作业（2026-12-13）──────────────────

var (
	procIsProcessInJob            = modkernel32.NewProc("IsProcessInJob")
	procQueryInformationJobObject = modkernel32.NewProc("QueryInformationJobObject")
	procGetCurrentProcess         = modkernel32.NewProc("GetCurrentProcess")
	procGetPriorityClass          = modkernel32.NewProc("GetPriorityClass")
	procSetPriorityClass          = modkernel32.NewProc("SetPriorityClass")
	procCreateProcessW            = modkernel32.NewProc("CreateProcessW")
)

const (
	createBreakawayFromJob = 0x01000000
	normalPriorityClass    = 0x00000020
)

func probeSelfInJob() (inJob bool, flags uint32, prio uint32, err error) {
	cur, _, _ := procGetCurrentProcess.Call()
	var flag int32
	r, _, e := procIsProcessInJob.Call(cur, 0, uintptr(unsafe.Pointer(&flag)))
	if r == 0 {
		return false, 0, 0, e
	}
	pr, _, _ := procGetPriorityClass.Call(cur)
	var ext jobObjectExtendedLimitInformation
	var ret uint32
	q, _, _ := procQueryInformationJobObject.Call(
		0, jobObjectExtendedLimitInformationClass,
		uintptr(unsafe.Pointer(&ext)), uintptr(unsafe.Sizeof(ext)),
		uintptr(unsafe.Pointer(&ret)),
	)
	if q != 0 {
		flags = ext.BasicLimitInformation.LimitFlags
	}
	return flag != 0, flags, uint32(pr), nil
}

func probeFileSize(path string) int64 {
	st, err := os.Stat(path)
	if err != nil {
		return 0
	}
	return st.Size()
}

func TestSandboxProbeHeartbeat(t *testing.T) {
	hb := os.Getenv("ECDI_SANDBOX_PROBE_HEARTBEAT")
	if hb == "" {
		return
	}
	f, err := os.OpenFile(hb, os.O_CREATE|os.O_WRONLY|os.O_APPEND, 0o644)
	if err != nil {
		t.Fatalf("open heartbeat file: %v", err)
	}
	defer f.Close()
	for i := 0; i < 60; i++ {
		if _, err := fmt.Fprintln(f, "tick"); err != nil {
			return
		}
		_ = f.Sync()
		time.Sleep(100 * time.Millisecond)
	}
}

func TestSandboxProbeBreakaway(t *testing.T) {
	hb := os.Getenv("ECDI_SANDBOX_PROBE_BREAKAWAY")
	if hb == "" {
		return
	}
	inJob, flags, prio, err := probeSelfInJob()
	if err != nil {
		t.Fatalf("probeSelfInJob: %v", err)
	}
	inInt := 0
	if inJob {
		inInt = 1
	}
	fmt.Printf("SELFJOB is_in_job=%d flags=0x%x prio=0x%x\n", inInt, flags, prio)
	if !inJob {
		t.Fatalf("meta-assertion failed: process not in Job Object")
	}

	exe, err := os.Executable()
	if err != nil {
		t.Fatalf("os.Executable: %v", err)
	}
	_ = os.Setenv("ECDI_SANDBOX_PROBE_HEARTBEAT", hb)
	_ = os.Unsetenv("ECDI_SANDBOX_PROBE_BREAKAWAY")

	cmdline := `"` + exe + `" -test.run=^TestSandboxProbeHeartbeat$`
	buf, err := syscall.UTF16FromString(cmdline)
	if err != nil {
		t.Fatalf("UTF16FromString: %v", err)
	}
	var si syscall.StartupInfo
	si.Cb = uint32(unsafe.Sizeof(si))
	var pi syscall.ProcessInformation
	r, _, e := procCreateProcessW.Call(
		0,
		uintptr(unsafe.Pointer(&buf[0])),
		0, 0, 0, // bInheritHandles=0：孙进程不继承 stdout 管道，避免拖住 WaitDelay
		uintptr(createBreakawayFromJob|createNoWindow),
		0, 0,
		uintptr(unsafe.Pointer(&si)),
		uintptr(unsafe.Pointer(&pi)),
	)
	if r == 0 {
		fmt.Printf("BREAKAWAY_DENIED err=%v\n", e)
		return
	}
	syscall.CloseHandle(syscall.Handle(pi.Process))
	syscall.CloseHandle(syscall.Handle(pi.Thread))

	deadline := time.Now().Add(2 * time.Second)
	for time.Now().Before(deadline) {
		if probeFileSize(hb) > 0 {
			break
		}
		time.Sleep(50 * time.Millisecond)
	}
	fmt.Printf("BREAKAWAY_SPAWNED pid=%d size=%d\n", pi.ProcessId, probeFileSize(hb))
}

func TestSandboxProbeNested(t *testing.T) {
	if os.Getenv("ECDI_SANDBOX_PROBE_NESTED") == "" {
		return
	}
	inJob, flags, prio, err := probeSelfInJob()
	if err != nil {
		t.Fatalf("probeSelfInJob: %v", err)
	}
	inInt := 0
	if inJob {
		inInt = 1
	}
	fmt.Printf("SELFJOB is_in_job=%d flags=0x%x prio=0x%x\n", inInt, flags, prio)
	if !inJob || prio != belowNormalPriorityClass {
		t.Fatalf("meta-assertion failed: inJob=%v prio=0x%x", inJob, prio)
	}

	hNestedRaw, _, err := procCreateJobObjectW.Call(0, 0)
	if hNestedRaw == 0 {
		t.Fatalf("CreateJobObjectW: %v", err)
	}
	hNested := syscall.Handle(hNestedRaw)
	defer syscall.CloseHandle(hNested)

	cur, _, _ := procGetCurrentProcess.Call()
	r, _, _ := procAssignProcessToJobObject.Call(uintptr(hNested), cur)
	if r == 0 {
		fmt.Println("NESTED_ASSIGN_DENIED")
		return
	}
	_, _, _ = procSetPriorityClass.Call(cur, uintptr(normalPriorityClass))
	pr, _, _ := procGetPriorityClass.Call(cur)
	fmt.Printf("NESTED_OK prio=0x%x\n", pr)
}

func TestSandbox_QuotingFidelity(t *testing.T) {
	dir := t.TempDir()
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()

	// 1. cmd 沙盒路径
	cfgCmd := defaultSandboxConfig()
	cfgCmd.Shell = "cmd"
	res := runCommandInSandbox(ctx, `echo "hello world"`, dir, 20, cfgCmd)
	if !res.OK || strings.TrimSpace(res.Output) != `"hello world"` || strings.Contains(res.Output, `\"`) {
		t.Fatalf("cmd 沙盒引号保真失败：ok=%v out=%q", res.OK, res.Output)
	}
	res = runCommandInSandbox(ctx, `for %i in ("hello world") do @echo [%~i]`, dir, 20, cfgCmd)
	if !res.OK || !strings.Contains(res.Output, "[hello world]") {
		t.Fatalf("cmd 沙盒 for 引号保真失败：ok=%v out=%q", res.OK, res.Output)
	}
	res = runCommandInSandbox(ctx, `echo "a b" && echo "c d"`, dir, 20, cfgCmd)
	if !res.OK || !strings.Contains(res.Output, `"a b"`) || !strings.Contains(res.Output, `"c d"`) || strings.Contains(res.Output, `\"`) {
		t.Fatalf("cmd 沙盒多段引号保真失败：ok=%v out=%q", res.OK, res.Output)
	}

	// 2. cmd 无沙盒回退路径（验证 hideChildWindow 保留 CmdLine）
	cfgUnsandboxed := SandboxConfig{Enabled: false, Shell: "cmd"}
	res = runCommandInSandbox(ctx, `echo "hello world"`, dir, 20, cfgUnsandboxed)
	if !res.OK || strings.TrimSpace(res.Output) != `"hello world"` || strings.Contains(res.Output, `\"`) {
		t.Fatalf("cmd 无沙盒引号保真失败：ok=%v out=%q", res.OK, res.Output)
	}

	// 3. cmd 后台作业路径（沙盒开/关）
	for _, enabled := range []bool{true, false} {
		cfgBg := defaultSandboxConfig()
		cfgBg.Enabled = enabled
		cfgBg.Shell = "cmd"
		var sink bytes.Buffer
		bp, err := startBackgroundProcess(`echo "hello world"`, dir, cfgBg, &sink)
		if err != nil {
			t.Fatalf("startBackgroundProcess(enabled=%v): %v", enabled, err)
		}
		waitErr := bp.wait()
		bp.close()
		out := strings.TrimSpace(decodeProcessOutput(sink.Bytes()))
		if waitErr != nil || out != `"hello world"` || strings.Contains(out, `\"`) {
			t.Fatalf("cmd 后台(enabled=%v)引号保真失败：err=%v out=%q", enabled, waitErr, out)
		}
	}

	// 4. pwsh / powershell（若本机存在）
	for _, sh := range []string{"pwsh", "powershell"} {
		if _, err := exec.LookPath(sh); err != nil {
			continue
		}
		cfgPS := defaultSandboxConfig()
		cfgPS.Shell = sh
		res = runCommandInSandbox(ctx, `Write-Output "hello world"`, dir, 20, cfgPS)
		if !res.OK || strings.TrimSpace(res.Output) != "hello world" || strings.Contains(res.Output, `\"`) {
			t.Fatalf("%s 引号保真失败：ok=%v out=%q", sh, res.OK, res.Output)
		}
	}
}

func TestSandbox_BreakawayCannotEscapeJob(t *testing.T) {
	exe, err := os.Executable()
	if err != nil {
		t.Fatalf("os.Executable: %v", err)
	}
	dir := t.TempDir()
	hb := filepath.Join(dir, "breakaway-hb.txt")
	t.Setenv("ECDI_SANDBOX_PROBE_BREAKAWAY", hb)

	cfg := defaultSandboxConfig()
	cfg.Shell = "cmd"
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	res := runCommandInSandbox(ctx, `"`+exe+`" -test.run=^TestSandboxProbeBreakaway$`, dir, 20, cfg)
	if !res.OK {
		t.Fatalf("breakaway 探针执行失败：%s", res.Output)
	}
	if !strings.Contains(res.Output, "is_in_job=1") {
		t.Fatalf("元断言失败（进程不在 Job Object 内）：%s", res.Output)
	}
	if strings.Contains(res.Output, "BREAKAWAY_DENIED") {
		return
	}
	if !strings.Contains(res.Output, "BREAKAWAY_SPAWNED") {
		t.Fatalf("未见预期输出：%s", res.Output)
	}
	pid := 0
	for _, f := range strings.Fields(res.Output) {
		if strings.HasPrefix(f, "pid=") {
			pid, _ = strconv.Atoi(strings.TrimPrefix(f, "pid="))
		}
	}
	if pid <= 0 {
		t.Fatalf("未解析到孙进程 pid：%s", res.Output)
	}
	if probeFileSize(hb) == 0 {
		t.Fatalf("孙进程未写出心跳文件（无法证明其曾存活）：%s", res.Output)
	}
	time.Sleep(400 * time.Millisecond)
	s1 := probeFileSize(hb)
	time.Sleep(700 * time.Millisecond)
	s2 := probeFileSize(hb)
	if s2 != s1 {
		t.Fatalf("作业关闭后孙进程仍在写心跳（s1=%d s2=%d），breakaway 逃逸成功！", s1, s2)
	}
	if sandboxProbeAlive(pid) {
		t.Fatalf("作业关闭后孙进程 pid=%d 仍存活", pid)
	}
}

func TestSandbox_NestedJobPreservesOuterLimits(t *testing.T) {
	exe, err := os.Executable()
	if err != nil {
		t.Fatalf("os.Executable: %v", err)
	}
	t.Setenv("ECDI_SANDBOX_PROBE_NESTED", "1")

	cfg := defaultSandboxConfig()
	cfg.Shell = "cmd"
	ctx, cancel := context.WithTimeout(context.Background(), 20*time.Second)
	defer cancel()
	res := runCommandInSandbox(ctx, `"`+exe+`" -test.run=^TestSandboxProbeNested$`, t.TempDir(), 20, cfg)
	if !res.OK {
		t.Fatalf("nested 探针执行失败：%s", res.Output)
	}
	if !strings.Contains(res.Output, "is_in_job=1") {
		t.Fatalf("元断言失败（进程不在 Job Object 内）：%s", res.Output)
	}
	if !strings.Contains(res.Output, "NESTED_ASSIGN_DENIED") && !strings.Contains(res.Output, "NESTED_OK prio=0x4000") {
		t.Fatalf("嵌套作业后外层优先级限制未保持：%s", res.Output)
	}
}
