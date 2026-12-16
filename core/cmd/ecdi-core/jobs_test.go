package main

import (
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"
	"unicode/utf8"
)

// ── 假进程：jobs_test 专用（不碰真平台原语）──────────────────────────

type fakeExit struct{ code int }

func (e *fakeExit) Error() string { return fmt.Sprintf("exit %d", e.code) }
func (e *fakeExit) ExitCode() int { return e.code }

type fakeProc struct {
	sink   io.Writer
	waitCh chan struct{}
	killCh chan struct{}
	code   int
	once   sync.Once
}

func (p *fakeProc) Write(b []byte) (int, error) { return p.sink.Write(b) }
func (p *fakeProc) exit(code int) {
	p.once.Do(func() {
		p.code = code
		close(p.waitCh)
	})
}

type fakeStart struct {
	mu    sync.Mutex
	procs []*fakeProc
	fail  error
}

func (f *fakeStart) start(command, cwd string, cfg SandboxConfig, sink io.Writer) (*bgProcess, error) {
	if f.fail != nil {
		return nil, f.fail
	}
	p := &fakeProc{sink: sink, waitCh: make(chan struct{}), killCh: make(chan struct{})}
	f.mu.Lock()
	f.procs = append(f.procs, p)
	f.mu.Unlock()
	return &bgProcess{
		wait: func() error {
			<-p.waitCh
			if p.code != 0 {
				return &fakeExit{code: p.code}
			}
			return nil
		},
		kill: func() {
			select {
			case <-p.killCh:
			default:
				close(p.killCh)
			}
			p.exit(-1)
		},
		close:    func() {},
		exitCode: func() int { return p.code },
	}, nil
}

func (f *fakeStart) last(t *testing.T) *fakeProc {
	t.Helper()
	f.mu.Lock()
	defer f.mu.Unlock()
	if len(f.procs) == 0 {
		t.Fatal("没有启动过假进程")
	}
	return f.procs[len(f.procs)-1]
}

type msgLog struct {
	mu   sync.Mutex
	msgs []map[string]any
}

func (l *msgLog) add(m map[string]any) {
	l.mu.Lock()
	l.msgs = append(l.msgs, m)
	l.mu.Unlock()
}

func (l *msgLog) all() []map[string]any {
	l.mu.Lock()
	defer l.mu.Unlock()
	return append([]map[string]any(nil), l.msgs...)
}

func (l *msgLog) wait(t *testing.T, what string, pred func(map[string]any) bool) map[string]any {
	t.Helper()
	deadline := time.Now().Add(3 * time.Second)
	for time.Now().Before(deadline) {
		for _, m := range l.all() {
			if pred(m) {
				return m
			}
		}
		time.Sleep(2 * time.Millisecond)
	}
	t.Fatalf("等不到 %s；已有消息：%v", what, l.all())
	return nil
}

func newFakeHub(t *testing.T) (*jobHub, *fakeStart, *msgLog) {
	t.Helper()
	f := &fakeStart{}
	l := &msgLog{}
	h := newJobHub(l.add)
	h.startProc = f.start
	return h, f, l
}

func isPhase(phase string) func(map[string]any) bool {
	return func(m map[string]any) bool { return m["t"] == "job" && m["phase"] == phase }
}

// ── ① 生命周期：start → output → end，且 start 挂对 tool_call ─────────

func TestJobHub_StartOutputEnd(t *testing.T) {
	h, f, l := newFakeHub(t)
	j, err := h.start("echo hi", ".", "b3", SandboxConfig{})
	if err != nil {
		t.Fatal(err)
	}
	start := l.wait(t, "job start", isPhase("start"))
	if start["id"] != j.id || start["call"] != "b3" || start["command"] != "echo hi" {
		t.Fatalf("start 字段不对：%v", start)
	}
	if j.id != "j1" {
		t.Fatalf("首个作业应为 j1，got %s", j.id)
	}

	p := f.last(t)
	if _, err := p.Write([]byte("hello\n")); err != nil {
		t.Fatal(err)
	}
	l.wait(t, "job output", isPhase("output"))
	j.flush() // 幂等：没有新内容就不该再发

	p.exit(0)
	end := l.wait(t, "job end", isPhase("end"))
	if end["status"] != "exited" || end["exitCode"].(int) != 0 {
		t.Fatalf("end 字段不对：%v", end)
	}
	// 有且仅有一条 end
	n := 0
	for _, m := range l.all() {
		if m["t"] == "job" && m["phase"] == "end" {
			n++
		}
	}
	if n != 1 {
		t.Fatalf("end 应恰好 1 条，got %d", n)
	}
	if h.running != 0 {
		t.Fatalf("running 计数未归零：%d", h.running)
	}
}

// ── ② I3：ask 挂起期不得发 job 消息；resume 后按 output → end 补发 ─────

func TestJobHub_PauseDefersEverything(t *testing.T) {
	h, f, l := newFakeHub(t)
	j, err := h.start("sleep", ".", "b1", SandboxConfig{})
	if err != nil {
		t.Fatal(err)
	}
	l.wait(t, "start", isPhase("start"))

	p := f.last(t)
	_, _ = p.Write([]byte("during-ask\n"))
	h.setPaused(true)
	j.flush()
	p.exit(0)
	deadline := time.Now().Add(2 * time.Second)
	for {
		j.mu.Lock()
		done := j.done
		j.mu.Unlock()
		if done || time.Now().After(deadline) {
			break
		}
		time.Sleep(2 * time.Millisecond)
	}
	time.Sleep(50 * time.Millisecond)
	for _, m := range l.all() {
		if m["t"] == "job" && m["phase"] != "start" {
			t.Fatalf("暂停期泄漏了 job 消息：%v", m)
		}
	}

	h.resume()
	out := l.wait(t, "补发的 output", isPhase("output"))
	if !strings.Contains(out["text"].(string), "during-ask") {
		t.Fatalf("补发内容不对：%v", out)
	}
	l.wait(t, "补发的 end", isPhase("end"))
	// 顺序：output 必须在 end 之前
	idx := func(pred func(map[string]any) bool) int {
		for i, m := range l.all() {
			if pred(m) {
				return i
			}
		}
		return -1
	}
	if idx(isPhase("output")) > idx(isPhase("end")) {
		t.Fatalf("output 应在 end 之前")
	}
}

// ── ③ 并发上限 ─────────────────────────────────────────────────────

func TestJobHub_ConcurrencyCap(t *testing.T) {
	h, _, _ := newFakeHub(t)
	for i := 0; i < jobMaxRunning; i++ {
		if _, err := h.start("block", ".", "b", SandboxConfig{}); err != nil {
			t.Fatalf("第 %d 个不该失败：%v", i+1, err)
		}
	}
	if _, err := h.start("block", ".", "b", SandboxConfig{}); err == nil ||
		!strings.Contains(err.Error(), "上限") {
		t.Fatalf("第 %d 个应被上限拒绝，got %v", jobMaxRunning+1, err)
	}
	h.shutdown()
}

// ── ④ 尾窗丢弃 + 总字节对账 ────────────────────────────────────────

func TestJobHub_RingWindowDropped(t *testing.T) {
	h, f, l := newFakeHub(t)
	j, err := h.start("chatty", ".", "b1", SandboxConfig{})
	if err != nil {
		t.Fatal(err)
	}
	p := f.last(t)
	chunk := strings.Repeat("a", 1024)
	for i := 0; i < 300; i++ { // 300KB > 256KB 窗口
		_, _ = p.Write([]byte(chunk))
	}
	j.flush()
	out := l.wait(t, "output", isPhase("output"))
	if out["bytes"].(int64) != int64(300*1024) {
		t.Fatalf("bytes 应报总产出 300KB，got %v", out["bytes"])
	}
	if out["dropped"].(int64) <= 0 {
		t.Fatalf("300KB 应触发丢弃，dropped=%v", out["dropped"])
	}
	if len(j.buf) != jobOutWindow {
		t.Fatalf("窗口应稳定在 %d，got %d", jobOutWindow, len(j.buf))
	}
	h.shutdown()
}

// ── ⑤ 读游标：同一段输出只读一次 ────────────────────────────────────

func TestJobHub_ReadCursor(t *testing.T) {
	h, f, _ := newFakeHub(t)
	j, err := h.start("x", ".", "b1", SandboxConfig{})
	if err != nil {
		t.Fatal(err)
	}
	p := f.last(t)
	_, _ = p.Write([]byte("hello"))
	r1 := j.renderLocked()
	if !strings.Contains(r1.Output, "hello") {
		t.Fatalf("首次读应含 hello：%s", r1.Output)
	}
	r2 := j.renderLocked()
	if strings.Contains(r2.Output, "hello") {
		t.Fatalf("第二次读不该重复 hello：%s", r2.Output)
	}
	if !strings.Contains(r2.Output, "暂无新输出") {
		t.Fatalf("无增量时应提示仍在运行：%s", r2.Output)
	}
	h.shutdown()
}

// ── ⑥ kill：终态 killed + 退出码 -1 ────────────────────────────────

func TestJobHub_Kill(t *testing.T) {
	h, f, l := newFakeHub(t)
	_, err := h.start("sleep", ".", "b1", SandboxConfig{})
	if err != nil {
		t.Fatal(err)
	}
	p := f.last(t)
	res := h.toolKill(map[string]any{"job_id": "j1"})
	if !res.OK || !strings.Contains(res.Output, "已终止") {
		t.Fatalf("kill 结果不对：%+v", res)
	}
	select {
	case <-p.killCh:
	default:
		t.Fatal("kill 没有调用平台原语")
	}
	end := l.wait(t, "end", isPhase("end"))
	if end["status"] != "killed" || end["exitCode"].(int) != -1 {
		t.Fatalf("kill 终态不对：%v", end)
	}
}

// ── ⑦ 启动失败：不占 id、不泄漏 running ─────────────────────────────

func TestJobHub_StartFailure(t *testing.T) {
	h, f, _ := newFakeHub(t)
	f.fail = fmt.Errorf("沙盒初始化失败")
	if _, err := h.start("x", ".", "b1", SandboxConfig{}); err == nil {
		t.Fatal("应返回启动失败")
	}
	if h.running != 0 || len(h.jobs) != 0 {
		t.Fatalf("启动失败后不该留下运行计数/作业：running=%d jobs=%d", h.running, len(h.jobs))
	}
	f2 := &fakeStart{}
	h.startProc = f2.start
	j, err := h.start("y", ".", "b2", SandboxConfig{})
	if err != nil {
		t.Fatal(err)
	}
	if j.id != "j1" {
		t.Fatalf("失败的启动不应消耗 id，got %s", j.id)
	}
	h.shutdown()
}

// ── ⑧ shutdown：在跑的作业全部强杀 ─────────────────────────────────

func TestJobHub_ShutdownKillsAll(t *testing.T) {
	h, f, l := newFakeHub(t)
	for i := 0; i < 3; i++ {
		if _, err := h.start("x", ".", "b", SandboxConfig{}); err != nil {
			t.Fatal(err)
		}
	}
	h.shutdown()
	f.mu.Lock()
	procs := append([]*fakeProc(nil), f.procs...)
	f.mu.Unlock()
	for i, p := range procs {
		select {
		case <-p.killCh:
		default:
			t.Fatalf("第 %d 个作业没有被 kill", i+1)
		}
	}
	if !h.closed {
		t.Fatal("shutdown 后应标记 closed")
	}
	// ★ I14：shutdown 必须把 end 发完（否则 journal 里 start 永远没有 end）。
	ends := 0
	for _, m := range l.all() {
		if m["t"] == "job" && m["phase"] == "end" {
			ends++
			if m["status"] != "killed" {
				t.Fatalf("shutdown 的 end 应为 killed：%v", m)
			}
		}
	}
	if ends != 3 {
		t.Fatalf("3 个在跑作业应各有一条 end，got %d", ends)
	}
}

// ── ⑨ GBK 输出在入口归一（decode.go）────────────────────────────

func TestJobSink_GBKDecodedToUTF8(t *testing.T) {
	withFakeGBK(t)
	j := &job{status: "running", started: time.Now(), dec: &streamDecoder{}}
	s := &jobSink{j: j}

	// 「中文」的 GBK 字节在两个 write 中间切开：0xD6 | 0xD0 0xCE 0xC4。
	if _, err := s.Write([]byte{0xD6}); err != nil {
		t.Fatal(err)
	}
	if _, err := s.Write([]byte{0xD0, 0xCE, 0xC4}); err != nil {
		t.Fatal(err)
	}
	j.mu.Lock()
	defer j.mu.Unlock()
	if string(j.buf) != "中文" {
		t.Fatalf("尾窗应是 UTF-8「中文」，got %q", j.buf)
	}
	if j.total != int64(len("中文")) {
		t.Fatalf("total 应按转码后字节计，got %d want %d", j.total, len("中文"))
	}
	if !utf8.Valid(j.buf) {
		t.Fatal("尾窗必须是合法 UTF-8（GUI/journal 只接受 UTF-8）")
	}
}

func TestJobFlush_DoesNotSplitRunes(t *testing.T) {
	h, _, l := newFakeHub(t)
	// 8191 个 ASCII + 一个 3 字节字符正好跨过 jobEmitChunk(8KB) 边界。
	payload := strings.Repeat("a", 8191) + "中" + strings.Repeat("b", 10)
	j := &job{
		status:    "running",
		hub:       h,
		started:   time.Now(),
		dec:       &streamDecoder{},
		stopFlush: make(chan struct{}),
	}
	j.buf = []byte(payload)
	j.total = int64(len(payload))

	j.flush()

	var text string
	for _, m := range l.all() {
		if m["t"] == "job" && m["phase"] == "output" {
			text += m["text"].(string)
		}
	}
	if text == "" {
		t.Fatal("flush 应至少发出一条 output")
	}
	if !utf8.ValidString(text) {
		t.Fatalf("output.text 必须是合法 UTF-8，got %q", text)
	}
	j.mu.Lock()
	emitted := j.emitted
	j.mu.Unlock()
	if emitted >= j.total {
		// 只有一块时也会对齐；不对齐的判据在下面（切点不能是续字节）。
	}
	if emitted < j.total && !utf8.RuneStart(j.buf[emitted]) {
		t.Fatalf("emitted=%d 落在字符中间（buf[emitted]=%#x）", emitted, j.buf[emitted])
	}
}

func TestJobRingTrim_DoesNotSplitRunes(t *testing.T) {
	j := &job{dec: &streamDecoder{}}
	chunk := []byte(strings.Repeat("中", 1000)) // 3000 B
	// 100 次 ≈ 300KB，超过 256KB 窗口后开始裁剪；汉字 3 字节 ⇒ 裁剪必然落在字符中间。
	for i := 0; i < 100; i++ {
		if _, err := (&jobSink{j: j}).Write(chunk); err != nil {
			t.Fatal(err)
		}
	}
	j.mu.Lock()
	defer j.mu.Unlock()
	if len(j.buf) > jobOutWindow {
		t.Fatalf("窗口超限：%d > %d", len(j.buf), jobOutWindow)
	}
	if !utf8.Valid(j.buf) {
		t.Fatal("窗口裁剪后尾窗必须是合法 UTF-8")
	}
	if !utf8.RuneStart(j.buf[0]) {
		t.Fatalf("窗口起点落在字符中间：%#x", j.buf[0])
	}
	if j.dropped <= 0 {
		t.Fatal("应记录被丢弃的字节")
	}
}

// ── 尾部切点：kill 与 job_output 都必须落在字符边界（2026-11-21）──────

// ★ 病历：`toolKill` 用 `j.total-4096` 直接切（起点是任意字节偏移），杀作业时
// 尾部第一行可能以半个汉字开头；`renderLocked` 里早就有回退循环，两处没共用。
// 起点**往前**退是"多给"（最多 2 字节），前进才是丢字 —— 判据落在合法性上。
func TestJobKill_TailOnCharBoundary(t *testing.T) {
	h, f, _ := newFakeHub(t)
	defer h.shutdown()
	if _, err := h.start("x", ".", "b1", SandboxConfig{}); err != nil {
		t.Fatal(err)
	}
	p := f.last(t)
	// total = 5000 ⇒ 尾部 4096 字节的起点是 904，正好落在 offset 903 的「汉」中间。
	data := strings.Repeat("a", 903) + "汉" + strings.Repeat("b", 5000-903-3)
	if _, err := p.Write([]byte(data)); err != nil {
		t.Fatal(err)
	}
	res := h.toolKill(map[string]any{"job_id": "j1"})
	if !res.OK {
		t.Fatalf("kill 应成功：%s", res.Output)
	}
	if !utf8.ValidString(res.Output) {
		t.Fatalf("kill 尾部输出不是合法 UTF-8（切在字符中间）")
	}
	if strings.ContainsRune(res.Output, '\uFFFD') {
		t.Fatalf("kill 尾部含 U+FFFD")
	}
}

// ★ 病历：`renderLocked` 里 `lost += 0` 是刻意的空操作 —— 只给尾部 16KB 时，
// 被跳过的中段既不再出现在后续读（readPos 已推到 total），也不进「已丢弃」。
// 模型看到「本轮新增 16.0KB」会以为看全了。判据：结果里必须有丢弃记账。
func TestJobOutput_SkippedBytesAccounted(t *testing.T) {
	h, f, _ := newFakeHub(t)
	defer h.shutdown()
	j, err := h.start("x", ".", "b1", SandboxConfig{})
	if err != nil {
		t.Fatal(err)
	}
	p := f.last(t)
	if _, err := p.Write([]byte(strings.Repeat("x", 20*1024))); err != nil {
		t.Fatal(err)
	}
	res := j.renderLocked()
	if !res.OK {
		t.Fatalf("render 失败：%s", res.Output)
	}
	if !strings.Contains(res.Output, "已丢弃") {
		t.Fatalf("跳过中段必须显式记账（已丢弃），got:\n%.200s", res.Output)
	}
	if !utf8.ValidString(res.Output) {
		t.Fatalf("输出不是合法 UTF-8")
	}
	// 元断言：记账之后「本轮新增」仍只报真正给出的量（16KB），不是 20KB。
	if !strings.Contains(res.Output, "已丢弃最早") {
		t.Fatalf("应在正文前给出「已丢弃最早 …」，got:\n%.200s", res.Output)
	}
}

func TestJobHub_TimerStoppedOnFinish(t *testing.T) {
	h, f, l := newFakeHub(t)
	defer h.shutdown()
	j, err := h.start("echo ok", ".", "b1", SandboxConfig{})
	if err != nil {
		t.Fatal(err)
	}
	p := f.last(t)
	p.exit(0)
	l.wait(t, "job end", isPhase("end"))

	j.mu.Lock()
	timer := j.timer
	j.mu.Unlock()
	if timer != nil {
		t.Fatal("作业结束后 timer 应已停止并置 nil")
	}
}

func TestJobHub_PrunesOldFinishedJobs(t *testing.T) {
	h, f, l := newFakeHub(t)
	defer h.shutdown()

	totalFinished := jobMaxFinished + 8
	for i := 0; i < totalFinished; i++ {
		j, err := h.start("echo", ".", fmt.Sprintf("b%d", i), SandboxConfig{})
		if err != nil {
			t.Fatal(err)
		}
		f.last(t).exit(0)
		wantID := j.id
		l.wait(t, "end "+wantID, func(m map[string]any) bool {
			return m["t"] == "job" && m["phase"] == "end" && m["id"] == wantID
		})
	}
	// 再起一个仍在跑的作业，不能被淘汰
	runningJob, err := h.start("sleep", ".", "b-run", SandboxConfig{})
	if err != nil {
		t.Fatal(err)
	}

	h.mu.Lock()
	jobCount := len(h.jobs)
	orderCount := len(h.order)
	_, oldestStillThere := h.jobs["j1"]
	_, newestFinishedThere := h.jobs[fmt.Sprintf("j%d", totalFinished)]
	_, runningStillThere := h.jobs[runningJob.id]
	h.mu.Unlock()

	wantCount := jobMaxFinished + 1
	if jobCount != wantCount || orderCount != wantCount {
		t.Fatalf("淘汰后应保留 %d 个作业（%d 已完成 + 1 运行中），got jobs=%d order=%d",
			wantCount, jobMaxFinished, jobCount, orderCount)
	}
	if oldestStillThere {
		t.Fatal("最旧的已完成作业 j1 应已被淘汰")
	}
	if !newestFinishedThere || !runningStillThere {
		t.Fatal("最新的已完成作业和运行中作业应保留")
	}
}

func TestJobTranscriptPersistence_Over256KBAndKillByUser(t *testing.T) {
	ws := t.TempDir()
	h, f, l := newFakeHub(t)
	h.setWorkspace(ws, "s-job-transcript")
	defer h.shutdown()

	j, err := h.start("echo big", ws, "b1", SandboxConfig{})
	if err != nil {
		t.Fatal(err)
	}
	startEv := l.wait(t, "start", func(m map[string]any) bool {
		return m["t"] == "job" && m["phase"] == "start" && m["id"] == j.id
	})
	tPath, _ := startEv["transcriptPath"].(string)
	if tPath == "" {
		t.Fatal("start event missing transcriptPath")
	}

	p := f.last(t)
	// Write >300KB so the 256KB ring buffer trims early bytes, while disk log keeps all of it.
	firstMarker := "FIRST_MARKER_LINE\n"
	if _, err := p.Write([]byte(firstMarker)); err != nil {
		t.Fatal(err)
	}
	big := strings.Repeat("0123456789abcdef\n", 18000) // ~306KB
	if _, err := p.Write([]byte(big)); err != nil {
		t.Fatal(err)
	}
	lastMarker := "LAST_MARKER_LINE\n"
	if _, err := p.Write([]byte(lastMarker)); err != nil {
		t.Fatal(err)
	}

	if !h.killByUser(j.id) {
		t.Fatal("killByUser should return true for running job")
	}
	endEv := l.wait(t, "end", func(m map[string]any) bool {
		return m["t"] == "job" && m["phase"] == "end" && m["id"] == j.id
	})
	if endEv["transcriptPath"] != tPath {
		t.Fatalf("end transcriptPath=%v want %q", endEv["transcriptPath"], tPath)
	}
	if h.killByUser(j.id) {
		t.Fatal("killByUser should return false after job ended")
	}

	abs := filepath.Join(ws, filepath.FromSlash(tPath))
	raw, err := os.ReadFile(abs)
	if err != nil {
		t.Fatalf("read transcript file: %v", err)
	}
	content := string(raw)
	if !strings.Contains(content, firstMarker) || !strings.Contains(content, lastMarker) {
		t.Fatal("disk transcript should preserve both early (ring-trimmed) and late output")
	}
	if !strings.Contains(content, "[end] status=killed") {
		t.Fatalf("disk transcript missing end footer: %q", content[max(0, len(content)-120):])
	}
}
