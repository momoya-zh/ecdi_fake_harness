package main

// session.go —— 真 core 的 agent loop 与协议映射（P3 规格 §4.2–§4.6）。
//
// 与假 core 的关键差别：
//   * 一轮对话不再是剧本，而是 **agent loop**：LLM 流式回复 →（有 tool_calls 时）
//     ask 门 → 真执行 → 结果回模型 → 续推，直到模型不再发起调用；
//   * **cancel 必须能打断 HTTP 流**（A6）——假 core 的 cancel 只在轮间生效，
//     真 core 在整轮期间开一个 listener goroutine 读 s.in，cancel 一到就
//     context.Cancel 正在进行的请求；
//   * 状态机形状、I3 自守、workspace 租约、client_id 回显与假 core 同构
//     （线层共用 wire/，交错拒绝规则逐条对应）。

import (
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"

	"ecdi-fake-core/internal/contextlog"
	"ecdi-fake-core/internal/memory"
	"ecdi-fake-core/internal/wire"
)

// ── L2 防爆（docs/session-persistence-decisions.md §7.3）────────────
//
// 四层：源头限流（工具已有的硬上限）→ 水位前移 → Stage 1 折叠 → Stage 2/3。
// 所有数字都是具名常量，不散落魔数（§7.2 验收要求）。
const (
	// Stage 1：原文估算 ≥ 70% 窗口时启用旧工具载荷折叠（粘性）。
	maskTriggerRatio = 0.70
	// 保留最近 N 条 tool 结果（及其 tool_call 参数）原文。
	maskKeepRecentTools = 4
	// 无 ctxCapacity 时的绝对载荷软上限：未折叠工具载荷 > 256KB 就折叠。
	maskAbsoluteBytes = 256 << 10
	// 小于这个体积的载荷不值得折（占位文案本身也要空间）。
	maskMinPayloadBytes = 1024
	maskHeadRunes       = 300
	maskTailRunes       = 200
	// 摘要输出上限（rune）与摘要输入占窗口的比例上限。
	summaryMaxRunes   = 2000
	summaryInputRatio = 0.60
	// 硬顶预留的估算误差（2%）。
	contextMarginRatio = 0.02
	// 子代理保留最近 N 条 tool 结果，其余折叠（子代理上下文是一次性探查）。
	agentMaskKeepRecent = 2
)

type session struct {
	in  <-chan wire.StampedLine
	out *wire.Out
	log func(string, ...any)
	stc *atomic.Int32

	turn    int
	blockNo atomic.Int64 // 块 id 计数器（★ v5：子代理并行后必须原子；见 nextBlockID）

	// ── v3：工作区租约（协议 §3.9；与假 core 同构）────────────────
	cwd       string
	pendingWs *pendingWorkspace

	// ── P3：模型与工具 ──────────────────────────────────────────
	llm        llmStreamer
	activeCfg  llmConfig
	orch                   *orchestratorState
	transientRetryHint     string
	orchBatchStartedInPlan bool
	allowTools             map[string]bool // --allow-tools 豁免名单（运行者配置，非启发式）
	// autoReadOnlyCmds = --allow-readonly-commands：只读命令跳过 ask（2026-12-05）。
	// ★ 判定住 readonly.go；它只改「弹不弹窗」，不改执行路径、不改 L1 沙箱。
	autoReadOnlyCmds bool
	// permissionMode = 当前权限模式（协议 v7 §3.15）：ask / edit。
	// ★ 只影响 write_file / edit_file 的 ask 门；命令、MCP 与只读命令白名单不受它影响。
	permissionMode string
	history        []chatMessage // 完整对话历史（跨轮累积；系统消息每请求现建，§4.5 切工作区即时生效）
	lastUsage      *chatUsage    // 最近一轮 API 返回的真值 usage（§1.1 条 7：不估算）

	// ── P3.6（协议 v4）：提供商注册表与热切换 ───────────────────
	// providers = 启动时经环境注入的全部提供商（GUI 为配置里的每一家
	// 注入 ECDI_PROVIDER_<SAN>_URL / _KEY；初始提供商额外走
	// --base-url/--model/--key/--provider-id 并注册进同一张表 ⇒ 切走再切回可用）。
	providers map[string]llmConfig
	// ctxCapacity = 当下分母（model 消息可覆盖；usage.context 逐轮下发，§3.7）。
	// maxOutput 同理（请求体 max_tokens）。
	ctxCapacity int
	maxOutput   int

	// ── L2 上下文持久与压缩（docs/session-persistence-decisions.md §7.2）───
	sessionID        string
	resumeID         string
	failSummarize    bool
	lastCompressTurn int
	ctxWriter        *contextlog.LogWriter

	// ── L2 防爆（§7.3）：请求视图折叠 + 内部估算锚点 ────────────────
	// maskOn/maskKeep 只影响 buildRequestMessages 的**视图**：不删消息节点、
	// 不改 s.history、不写 context.jsonl（tool_call/tool 配对与 compact 的
	// replaces 索引因此天然保持不变）。
	maskOn          bool
	maskKeep        int
	maskNoticedTurn int
	// usageBase* = 上一次 API usage 对应的“视图基准”。它只是内部防爆判据的
	// 下限校准，绝不写进发给 GUI 的 usage（D1：usage 只发 API 真值）。
	// 任何视图变化（折叠档位/压缩/换模型/换工作区）都必须让它失效——
	// 否则会拿“折叠后的 prompt_tokens”去判断“要不要折叠原文视图”，
	// 得出 50% 的假水位然后在下一个请求直接爆窗。
	usageBaseTokens int
	usageBaseLen    int
	usageBaseTier   int
	usageBaseValid  bool
	toolDefsEst     int
	toolDefsEstOK   bool

	// ── L3 记忆文件（docs/session-persistence-decisions.md §8）────────
	memResult *memory.MemoryResult

	// ── P3.7（协议 v5）：子代理（docs/subagent-v5-plan.md）──────────
	agents   agentOpts     // --agents 一族；on=false 时整条委派路径不存在
	agentNo  atomic.Int64  // 子代理 id 计数器（a1 / a2 …），与块 id 分空间
	agentSem chan struct{} // 并发上限信号量（容量 = agents.maxParallel）

	// ── 协议 v6：后台长任务（docs/background-job-plan.md）──────────────
	jobs *jobHub

	// ── 协议 v7：一次性会话定时器（timers.go）─────────────────────────
	timers *timerHub

	// ── MCP Host：外部工具能力（docs/mcp-host-plan.md）───────────────
	mcp *mcpHub
	// mcpConfigPath/mcpTimeout：启动参数存档——工作区切换要按**同一份**显式
	// 配置与新 cwd 重发现（rebuildMCPHubForWorkspace），不能靠猜。
	mcpConfigPath    string
	mcpTimeout       time.Duration
	mcpAutoDiscovery bool // script 无显式 MCP 配置时保持离线、无外部副作用

	// ── 回合级检查点（.ecdi/checkpoints/<session>/t<turn>/）──────
	checkpoints   *checkpointStore
	rollbackNotes []string
}

// pendingWorkspace = 一个已受理、尚未应答的工作区请求（与假 core 同构）。
type pendingWorkspace struct {
	requestID  string
	requestRaw string
	resolved   string
}

type permConfig struct {
	mode             string
	autoReadOnlyCmds bool
}

func newSession(cfg llmConfig, allowTools []string, providerEnv map[string]llmConfig,
	resumeID, sessionID, workspace string, failSummarize bool, ag agentOpts,
	mcpConfig string, mcpTimeout time.Duration, perm permConfig,
	in <-chan wire.StampedLine, stc *atomic.Int32, log func(string, ...any),
	outW io.Writer) (*session, error) {
	return newSessionWithOrch(cfg, allowTools, providerEnv, resumeID, sessionID, workspace,
		failSummarize, ag, mcpConfig, mcpTimeout, perm, orchConfig{}, in, stc, log, outW)
}

func newSessionWithOrch(cfg llmConfig, allowTools []string, providerEnv map[string]llmConfig,
	resumeID, sessionID, workspace string, failSummarize bool, ag agentOpts,
	mcpConfig string, mcpTimeout time.Duration, perm permConfig, ocfg orchConfig,
	in <-chan wire.StampedLine, stc *atomic.Int32, log func(string, ...any),
	outW io.Writer) (*session, error) {

	initPerm := perm.mode
	if !validPermissionMode(initPerm) {
		initPerm = permissionAsk
	}
	stream, err := newLLMStreamer(cfg, log)
	if err != nil {
		return nil, err
	}
	var orchState *orchestratorState
	if ocfg.enabled {
		execStream, err := newLLMStreamer(ocfg.executor, log)
		if err != nil {
			return nil, fmt.Errorf("初始化实施模型失败: %w", err)
		}
		appMode := ocfg.approval
		if !validOrchApproval(appMode) {
			appMode = orchApprovalAuto
		}
		maxH := ocfg.maxHandoffs
		if maxH < 1 {
			maxH = orchDefaultMaxHandoffs
		}
		orchState = &orchestratorState{
			enabled:     true,
			phase:       orchPhasePlan,
			approval:    appMode,
			maxHandoffs: maxH,
			plannerCfg:  cfg,
			plannerLLM:  stream,
			executorCfg: ocfg.executor,
			executorLLM: execStream,
		}
	}
	s := &session{
		in:               in,
		out:              wire.NewOut(outW, false),
		log:              log,
		stc:              stc,
		llm:              stream,
		activeCfg:        cfg,
		orch:             orchState,
		allowTools:       map[string]bool{},
		autoReadOnlyCmds: perm.autoReadOnlyCmds,
		permissionMode:   initPerm,
		providers:       map[string]llmConfig{},
		ctxCapacity:     cfg.Context,
		maxOutput:       cfg.MaxOutput,
		sessionID:       sessionID,
		resumeID:        resumeID,
		failSummarize: failSummarize,
		agents:          ag.normalized(),
	}
	s.agentSem = make(chan struct{}, s.agents.maxParallel)
	s.jobs = newJobHub(s.emit)
	s.timers = newTimerHub(s.emit)
	if s.sessionID == "" {
		s.sessionID = "s-real-1"
	}
	// 初始提供商注册进同一张表（切走再切回可用）；环境注入的其余提供商随后并入。
	if cfg.ProviderID != "" {
		s.providers[cfg.ProviderID] = cfg
	}
	for id, pc := range providerEnv {
		if _, dup := s.providers[id]; !dup {
			s.providers[id] = pc
		}
	}
	s.log("providers registered: %d (initial=%q)", len(s.providers), cfg.ProviderID)
	for _, t := range allowTools {
		if t = strings.TrimSpace(t); t != "" {
			s.allowTools[t] = true
		}
	}
	if workspace != "" {
		if norm, err := wire.NormalizeWorkspace(workspace); err == nil {
			s.cwd = norm
		}
	}
	if s.cwd == "" {
		if wd, err := os.Getwd(); err == nil {
			if norm, err := wire.NormalizeWorkspace(wd); err == nil {
				s.cwd = norm
			}
		}
	}

	// ── MCP Host 初始化（发现并启动配置的服务，拉取工具列表）──
	// ★ 2026-11-06：配置层错误也保留 hub（带 status.Problem）——产品面要靠它
	//   把"配置坏了"与"根本没配"分开；只打 stderr 等于没发生（见 mcp.go Status）。
	s.mcpConfigPath = mcpConfig
	s.mcpTimeout = mcpTimeout
	s.mcpAutoDiscovery = strings.ToLower(strings.TrimSpace(cfg.Driver)) != llmDriverScript || mcpConfig != ""
	if s.mcpAutoDiscovery {
		if mcpHub, err := NewMCPHub(mcpConfig, s.cwd, mcpTimeout); mcpHub != nil {
			mcpHub.onStatusChange = s.onMCPStatusChange
			s.mcp = mcpHub
			if err != nil {
				s.log("WARNING: mcp hub initialization failed: %v", err)
			} else if len(s.mcp.ToolDefs()) > 0 {
				s.log("mcp hub initialized: %d tools registered", len(s.mcp.ToolDefs()))
			}
		} else if err != nil {
			s.log("WARNING: mcp hub initialization failed: %v", err)
		}
	}

	// L2 resume 处理：从 .meta.json + .jsonl 获取 lastSeq 续号与块序号，从 .context.jsonl 顺序重放历史
	if s.resumeID != "" {
		s.sessionID = s.resumeID
		var lastSeq int64 = -1
		metaPath := filepath.Join(s.cwd, ".ecdi", "sessions", s.sessionID+".meta.json")
		if meta, err := contextlog.ReadMeta(metaPath); err == nil {
			lastSeq = meta.LastSeq
			if s.ctxCapacity == 0 && meta.ContextLimit > 0 {
				s.ctxCapacity = int(meta.ContextLimit)
			}
		}
		journalPath := filepath.Join(s.cwd, ".ecdi", "sessions", s.sessionID+".jsonl")
		jMaxSeq, jMaxBlockNo, jMaxTurn := contextlog.ScanJournalState(journalPath)
		if jMaxSeq > lastSeq {
			lastSeq = jMaxSeq
		}
		if lastSeq >= 0 {
			startSeq := lastSeq + 1
			s.out.SetSeq(startSeq)
			if jMaxBlockNo < int(startSeq) {
				jMaxBlockNo = int(startSeq)
			}
			s.log("resumed session %s: starting seq=%d (lastSeq=%d, blockNo=%d)", s.sessionID, startSeq, lastSeq, jMaxBlockNo)
		}
		s.blockNo.Store(int64(jMaxBlockNo))
		s.turn = jMaxTurn
		ctxPath := filepath.Join(s.cwd, ".ecdi", "sessions", s.sessionID+".context.jsonl")
		if msgs, err := contextlog.Replay(ctxPath); err == nil {
			for _, m := range msgs {
				var calls []apiToolCall
				for _, tc := range m.ToolCalls {
					calls = append(calls, apiToolCall{
						ID: tc.ID, Type: tc.Type, Index: tc.Index,
						Function: funcSpec{Name: tc.Function.Name, Arguments: tc.Function.Arguments},
					})
				}
				s.history = append(s.history, chatMessage{
					Role: m.Role, Content: m.Content, ToolCalls: calls, ToolCallID: m.ToolCallID,
				})
			}
			s.log("replayed %d messages from %s", len(s.history), ctxPath)
		}
		if w, err := contextlog.OpenLogWriter(ctxPath); err == nil {
			s.ctxWriter = w
		}
	} else {
		s.ensureCtxWriter()
	}

	s.checkpoints = newCheckpointStore(s.cwd, s.sessionID)
	s.jobs.setWorkspace(s.cwd, s.sessionID)
	if s.resumeID != "" {
		s.checkpoints.loadFromDisk()
	}

	s.loadMemories()

	// hello（协议 §3.1）：seq 0、caps 声明 tools/ask/workspace/model（script 不虚声明 model）；
	// context 按 D1 真值纪律——运行者没声明就**不发**（GUI 显示 —），不猜。
	// ★ v6（2026-11-05）：protocol 6（新增控制面消息 t:"job"）。版本号回答
	//   「有哪些消息类型」，caps 回答「这一份 core 实际提供哪几组能力」——
	//   两者并存，不互相替代。"jobs" 随后台任务实现恒声明。
	caps := []string{"tools", "ask", "workspace", "permission", "checkpoints"}
	if strings.ToLower(strings.TrimSpace(cfg.Driver)) != llmDriverScript {
		caps = append(caps, "model") // script 没有真实模型列表，不向 GUI 虚声明可切换
	}
	caps = append(caps, "jobs", "timers")
	if s.agents.on {
		caps = append(caps, "agents")
	}
	if s.orch != nil && s.orch.enabled {
		caps = append(caps, "orchestrator")
	}
	// ★ mcp 状态快照（2026-11-06）：启动期一次性快照，随 hello 下发。
	//   ★ caps.mcp 的含义不变：**已注册 ≥1 个外部工具**（GUI 据此知道工具表里有
	//     外部工具）；而 hello.mcp 只要**发现/尝试过配置**就发——全失败/全禁用
	//     时 caps 不声明，但产品面必须能说"你那个 mcp.json 我读了，坏在这里"。
	var mcpStatus mcpHubStatus
	if s.mcp != nil {
		mcpStatus = s.mcp.Status()
		if len(s.mcp.ToolDefs()) > 0 {
			caps = append(caps, "mcp")
		}
	}
	hello := map[string]any{"t": "hello", "protocol": 7, "core": "0.7.0",
		"session": s.sessionID, "caps": caps, "permission": s.permissionMode}
	if mcpStatus.hasEvidence() {
		hello["mcp"] = mcpStatus
	}
	if s.ctxCapacity > 0 {
		hello["context"] = s.ctxCapacity
	}
	if s.memResult != nil && len(s.memResult.Files) > 0 {
		hello["memories"] = s.memResult.Files
	}
	if orchPayload := s.orchestratorHelloPayload(); orchPayload != nil {
		hello["orchestrator"] = orchPayload
	}
	s.emit(hello)
	s.log("hello sent (seq=%d, session=%s); initial workspace: %s; model=%s", s.out.Seq()-1, s.sessionID, s.cwd, cfg.Model)

	// ★ MCP 启动失败必须说出来（2026-11-06）：hello.mcp 是结构化状态，GUI 能显示
	//   卡片/副标；但"失败"本身是一次事件，按本仓既有口径发 system 块
	//   （与 emitMCPNotices 同一处置）——用户模式默认界面也能看见，且进 journal。
	//   ★ 成功不刷屏：状态在副标/卡里，不往转录里塞例行成功行。
	if mcpStatus.Problem != "" {
		s.emitNotice("[MCP] 配置错误："+mcpStatus.Problem, false)
	}
	for _, f := range mcpStatus.Failed {
		s.emitNotice(fmt.Sprintf("[MCP] 服务 %s 启动失败：%s（本次未启用）", f.Name, f.Error), false)
	}

	// ★ L1 沙盒自检失败（2026-11-21）：与 MCP 失败同一处置——成功不刷屏，失败必须可见。
	//   后果是 run_command 与 job_* **全线**不可用，用户不该等到点了命令才读到一句英文
	//   Win32 原文。自检由 main.go 在 newSession 之前跑（测试构造的 session 没有这一步，
	//   所以既有夹具/探针的转录逐位不变）。
	//   ★ 出路（--sandbox=false）由错误文本自带（sandbox_windows.go sandboxStartHint），
	//     这里只补"后果"——同一句话里喊两遍同一个 flag 会让人读不下去。
	if err := getSandboxProbeErr(); err != nil {
		s.emitNotice("[沙盒] 自检失败："+clipRunes(err.Error(), 260)+
			"；run_command 与后台任务（job_*）将全部失败", false)
	}

	// L3 记忆通知（§8.2 / §8.3）：
	// 1. resume 且存在已加载记忆文件 ⇒ 发一条 kind:"system" 提示「记忆已更新」
	if s.resumeID != "" && s.memResult != nil && len(s.memResult.LoadedFiles) > 0 {
		nid := s.nextBlockID()
		s.emit(map[string]any{"t": "block_start", "id": nid, "kind": "system", "text": "[记忆已更新]"})
		s.emit(map[string]any{"t": "block_end", "id": nid, "ok": true})
	}
	// 2. 超限跳过文件提示
	if s.memResult != nil && len(s.memResult.SkippedFiles) > 0 {
		var skippedNames []string
		for _, f := range s.memResult.SkippedFiles {
			skippedNames = append(skippedNames, f.Name)
		}
		nid := s.nextBlockID()
		s.emit(map[string]any{
			"t": "block_start", "id": nid, "kind": "system",
			"text": fmt.Sprintf("[记忆文件超限已跳过: %s]", strings.Join(skippedNames, ", ")),
		})
		s.emit(map[string]any{"t": "block_end", "id": nid, "ok": true})
	}

	return s, nil
}

func (s *session) loadMemories() {
	if s.cwd == "" {
		return
	}
	res, err := memory.Load(s.cwd, s.ctxCapacity)
	if err != nil {
		s.log("failed to load memories: %v", err)
		return
	}
	s.memResult = res
	s.log("loaded memories: %d loaded, %d skipped, %d topics",
		len(res.LoadedFiles), len(res.SkippedFiles), len(res.Topics))
}

func (s *session) emitMemories() {
	items := []memory.FileItem{}
	if s.memResult != nil && len(s.memResult.Files) > 0 {
		items = s.memResult.Files
	}
	s.emit(map[string]any{"t": "memories", "items": items})
}

func (s *session) isWorkspaceMemoryPath(rawPath string) bool {
	if s.cwd == "" || strings.TrimSpace(rawPath) == "" {
		return false
	}
	abs, err := resolveInWorkspace(s.cwd, rawPath)
	if err != nil {
		return false
	}
	cleanAbs := filepath.Clean(abs)
	if strings.EqualFold(cleanAbs, filepath.Clean(filepath.Join(s.cwd, "AGENTS.md"))) {
		return true
	}
	if !strings.HasSuffix(strings.ToLower(filepath.Base(cleanAbs)), ".md") {
		return false
	}
	memDir := filepath.Clean(filepath.Join(s.cwd, ".ecdi", "memory"))
	topicsDir := filepath.Clean(filepath.Join(memDir, "topics"))
	dir := filepath.Clean(filepath.Dir(cleanAbs))
	return strings.EqualFold(dir, memDir) || strings.EqualFold(dir, topicsDir)
}

func (s *session) ensureCtxWriter() *contextlog.LogWriter {
	if s.ctxWriter != nil {
		return s.ctxWriter
	}
	if s.sessionID == "" || s.cwd == "" {
		return nil
	}
	ctxPath := filepath.Join(s.cwd, ".ecdi", "sessions", s.sessionID+".context.jsonl")
	if _, err := os.Stat(filepath.Dir(ctxPath)); err == nil {
		if w, err := contextlog.OpenLogWriter(ctxPath); err == nil {
			s.ctxWriter = w
		}
	}
	return s.ctxWriter
}

// ── 出站薄包装（与假 core 同形；真 core 没有 drop-seq 旋钮）────────

func (s *session) emit(payload map[string]any) { s.out.Emit(payload) }
func (s *session) st() wire.State              { return wire.StateOf(s.stc.Load()) }

// emitBlock：发一条 block_start，按需挂上 v5 的归属字段（协议 §3.3）。
// agentID/parentID 皆空 = 根代理的块，payload 与今天逐字节一致。
func (s *session) emitBlock(payload map[string]any, agentID, parentID string) {
	if agentID != "" {
		payload["agent"] = agentID
	}
	if parentID != "" {
		payload["parent"] = parentID
	}
	s.emit(payload)
}

func (s *session) setState(v wire.State) {
	s.stc.Store(wire.CodeOf(v))
	s.emit(map[string]any{"t": "state", "value": string(v)})
}

// nextBlockID：块 id（b1 / b2 …）。★ v5 起**原子**——子代理并行后有两路
// goroutine 同时分配块号，非原子的「读-加-写」会给出重复 id（I1 的直接违反）。
// ★ 刻意只有**一个**计数器、不按代理前缀分空间：id 只要流内唯一即满足契约，
//
//	归属由 `agent` 字段表达；分空间会让根代理的 id 也变（今天是 b1/b2…），
//	而「--agents 关闭时逐字节不变」是回归基线的前提。
func (s *session) nextBlockID() string {
	return fmt.Sprintf("b%d", s.blockNo.Add(1))
}

// ── 主循环 ──────────────────────────────────────────────────────

func (s *session) run() error {
	defer s.jobs.shutdown()
	defer s.timers.shutdown()
	defer func() {
		if s.mcp != nil {
			s.mcp.Close()
		}
	}()
	defer func() {
		if s.ctxWriter != nil {
			_ = s.ctxWriter.Close()
		}
	}()
	s.log("waiting for gui hello")
	for {
		var fireCh <-chan *scheduledTimer
		if s.timers != nil {
			fireCh = s.timers.fireCh
		}
		select {
		case sl, ok := <-s.in:
			if !ok {
				s.log("stdin EOF — exiting")
				return nil
			}
			if s.processLine(sl) {
				return nil
			}
		case tm := <-fireCh:
			if tm == nil {
				continue
			}
			// Prioritize any already-queued gui->core message (e.g. bye or timer_cancel).
			select {
			case sl, ok := <-s.in:
				if !ok {
					s.log("stdin EOF — exiting")
					return nil
				}
				if s.processLine(sl) {
					return nil
				}
			default:
			}
			if fired, ok := s.timers.consumeFire(tm.id); ok {
				s.handleTimerPrompt(fired)
			}
		}
	}
}

// processLine：轮间的一条 gui→core 消息。返回 true = 已发 bye，调用方该退出。
// （轮内到达的消息由 turnListener 收走、轮后经 drain 回到这里处置——
//
//	判据用的是**到达态**戳，所以「轮内抢跑的 prompt」在这里照样被拒绝。）
func (s *session) processLine(sl wire.StampedLine) bool {
	msg := wire.ParseGui(sl.Text)
	arrived := wire.StateOf(sl.St)
	switch msg.T {
	case "hello":
		s.log("hello received: seq=%d", msg.Seq)
		if s.out.Seq() == 1 && msg.Seq != 0 {
			s.log("WARNING: gui hello.seq=%d (spec requires 0)", msg.Seq)
		}
	case "prompt":
		s.log("prompt received: %q (arrived=%s)", msg.Text, arrived)
		if s.pendingWs != nil {
			s.rejectPrompt(msg, "工作区请求未决（一次只允许一个），本轮 prompt 被拒绝")
			return false
		}
		if arrived != wire.StateIdle {
			s.rejectPrompt(msg, fmt.Sprintf("prompt 到达时状态是 %s，只接受 idle 时的 prompt", arrived))
			return false
		}
		s.handlePromptWithImages(msg.Text, msg.ClientID, msg.Images)
	case "workspace":
		s.handleWorkspace(msg, arrived)
	case "model":
		s.handleModelSwitch(msg, arrived)
	case "mode":
		s.handleModeSwitch(msg, arrived)
	case "checkpoint":
		s.handleCheckpoint(msg, arrived)
	case "mcp_reload":
		s.handleMCPReload(msg, arrived)
	case "timer_cancel":
		if s.timers != nil {
			s.timers.cancel(msg.ID, "user")
		}
	case "job_kill":
		if s.jobs != nil {
			s.jobs.killByUser(msg.ID)
		}
	case "cancel":
		s.log("cancel received between turns (state=%s) — ignored", s.st())
	case "answer":
		s.log("WARNING: answer for unknown/expired ask %q", msg.ID)
	case "bye":
		s.log("bye received — exiting")
		// ★ I14：bye 之前必须把在跑作业的 end 发完（否则 journal 里留下
		//   "有 start 无 end" 的作业，历史回放时它永远停在运行中）。
		s.jobs.shutdown()
		s.timers.shutdown()
		if s.mcp != nil {
			s.mcp.Close()
		}
		s.emit(map[string]any{"t": "bye", "reason": "eof", "code": 0})
		return true
	default:
		s.log("ignoring unknown gui message type %q (I5)", msg.T)
	}
	return false
}

// ── 一轮交互：agent loop ────────────────────────────────────────

func (s *session) handleTimerPrompt(tm *scheduledTimer) {
	if tm == nil {
		return
	}
	text := fmt.Sprintf("[定时触发 %s] %s", tm.id, tm.prompt)
	s.handlePromptWithImages(text, "timer-"+tm.id, nil)
}

func (s *session) handlePrompt(text, clientID string) {
	s.handlePromptWithImages(text, clientID, nil)
}

func (s *session) handlePromptWithImages(text, clientID string, imagePaths []string) {
	if len(imagePaths) > maxPromptImages {
		s.rejectPrompt(wire.GuiMsg{ClientID: clientID},
			fmt.Sprintf("单条消息最多附带 %d 张图片（收到 %d 张）", maxPromptImages, len(imagePaths)))
		return
	}
	var imgs []chatImage
	var echoImages []string
	for _, p := range imagePaths {
		ci, _, err := loadWorkspaceImage(s.cwd, p, readImageDefaultMaxDim, "")
		if err != nil {
			s.rejectPrompt(wire.GuiMsg{ClientID: clientID},
				fmt.Sprintf("加载附带图片失败（%s）：%v", p, err))
			return
		}
		imgs = append(imgs, ci)
		echoImages = append(echoImages, ci.Path)
	}

	s.turn++
	if s.orch != nil && s.orch.enabled {
		s.orch.handoffCount = 0
		if s.orch.phase != orchPhasePlan {
			s.switchOrchestratorPhase(orchPhasePlan, "新回合进入规划阶段")
		}
	}
	s.checkpoints.beginTurn(s.turn, clipRunes(strings.TrimSpace(text), 80))
	s.setState(wire.StateRunning)
	s.ensureCtxWriter()

	// ── L2 防爆预检（§7.3）────────────────────────────────────────
	// 轮首就把“即将追加的新 user 消息”计入硬顶判据（旧实现只看上一轮 API 的
	// lastUsage，不含新消息），并在压缩成功后用**重算的估算**再判一次——
	// 旧代码拿压缩前的 occupancy 判 100%，会出现“压完还是拒”。
	extra := contextlog.MessageOverheadTokens + contextlog.EstimateStringTokens(text)
	for _, img := range imgs {
		extra += estimateImageTokens(img)
	}
	if _, ok := s.ensureContextBudget(extra); !ok {
		s.setState(wire.StateIdle)
		return
	}

	// ① 回显用户（协议 §4 + I9；缺失 client_id 补 auto- 前缀本地 id——
	//    与假 core 同一条理由：core 声明了 v3，就不能由自己写出违规消息）。
	echoID := clientID
	if echoID == "" {
		echoID = fmt.Sprintf("auto-%d", s.turn)
		s.log("WARNING: prompt without client_id — echoing synthesised id %q", echoID)
	}
	userID := s.nextBlockID()
	startEv := map[string]any{"t": "block_start", "id": userID,
		"kind": "user", "text": text, "client_id": echoID}
	if len(echoImages) > 0 {
		startEv["images"] = echoImages
	}
	s.emit(startEv)
	s.emit(map[string]any{"t": "block_end", "id": userID, "ok": true})

	// ② 历史追加用户消息（多轮累积；系统消息不进历史，见 buildRequestMessages）
	//    新用户轮开始前清理历史 assistant 消息里的 reasoning_content，仅在当前轮次的工具循环内保留。
	for i := range s.history {
		s.history[i].ReasoningContent = ""
		s.history[i].ReasoningSignature = ""
		s.history[i].RedactedThinking = nil
	}
	llmContent := text
	if strings.TrimSpace(llmContent) == "" && len(imgs) > 0 {
		llmContent = "请查看附带的图片。"
	}
	s.history = append(s.history, chatMessage{Role: "user", Content: llmContent, Images: imgs})
	if s.ctxWriter != nil {
		ctxText := text
		if len(echoImages) > 0 {
			note := "[附带图片: " + strings.Join(echoImages, ", ") + "]"
			if strings.TrimSpace(ctxText) == "" {
				ctxText = note
			} else {
				ctxText += "\n" + note
			}
		}
		_ = s.ctxWriter.AppendMsg(contextlog.Message{Role: "user", Content: ctxText})
	}

	// ③ 整轮期间的输入监听：cancel 打断 HTTP 流（A6）、answer 喂给 ask 门、
	//    prompt/workspace 先进 deferred 队列（轮后按**到达态**处置——
	//    stampedLine 的戳保证「轮内到达」不会被误判成「轮后到达」）。
	turnCtx, cancelTurn := context.WithCancel(context.Background())
	answerCh := make(chan wire.GuiMsg, 4)
	l := &turnListener{sess: s, cancel: cancelTurn, answers: answerCh, done: make(chan struct{})}
	l.start()

	canceled := s.chatLoop(turnCtx, answerCh)
	cancelTurn()
	l.stop() // listener 退出后 s.in 的消费者只剩主循环（两个消费者 = 抢消息）

	if l.exitBye {
		s.log("bye during turn — exiting")
		s.jobs.shutdown()
		s.timers.shutdown()
		if s.mcp != nil {
			s.mcp.Close()
		}
		s.emit(map[string]any{"t": "bye", "reason": "eof", "code": 0})
		os.Exit(0)
	}
	// 轮内到达、被 listener 收走的 prompt/workspace：按到达态补处置。
	//（到达态 = 戳；即便此刻已回 idle，§3.2/§3.9 的判据也是「到达时刻」。）
	for _, sl := range l.drain() {
		s.processLine(sl)
	}

	// ④ usage（API 真值；API 没给就**不发**——估算 = 编造读数）。
	//   ★ v4：带 context 分母（§3.7 按轮覆盖——热切换改变容量后 GUI 的
	//     百分比环靠它跟上）。
	if s.lastUsage != nil {
		u := map[string]any{"t": "usage", "turn": s.turn,
			"input": s.lastUsage.PromptTokens, "output": s.lastUsage.CompletionTokens}
		if s.ctxCapacity > 0 {
			u["context"] = s.ctxCapacity
		}
		s.emit(u)
	}

	// ④b 回合检查点：本轮有成功写入的文件才落盘并通知 GUI
	s.commitTurnCheckpoint()

	// ⑤ 状态收尾（cancel 路径与假 core 同形：cancelled → idle）
	if canceled {
		s.setState(wire.StateCancelled)
	}
	s.setState(wire.StateIdle)
}

// listenDuringTurn 已由 turnListener 取代（见下）——turn 期间必须有人读 stdin，
// 否则用户点「停止」永远到不了正在进行的 HTTP 流。

// turnListener = 整轮运行期间的 stdin 消费者（P3 与假 core 的关键差别）。
//
//   - cancel → cancelTurn()：正在进行的 HTTP 流立刻断（A6 的机制本体）；
//   - answer → answers 通道（ask 门消费）；
//   - bye    → exitBye + cancelTurn（handlePrompt 收尾后按协议发 bye 并退出）；
//   - prompt/workspace → **deferred 队列**：不就地处置（此刻状态机正在轮中间，
//     就地处置容易和 handlePrompt 的状态写入交错），轮后由 handlePrompt 用
//     **到达态**戳统一处置——「轮内到达」不会被误判成「轮后到达」。
type turnListener struct {
	sess    *session
	cancel  context.CancelFunc
	answers chan wire.GuiMsg
	done    chan struct{} // close = 本轮结束，listener 退出

	mu       sync.Mutex
	deferred []wire.StampedLine
	exitBye  bool
	wg       sync.WaitGroup
}

func (l *turnListener) start() {
	l.wg.Add(1)
	go func() {
		defer l.wg.Done()
		for {
			select {
			case sl, ok := <-l.sess.in:
				if !ok {
					// stdin EOF（GUI 关了管道）：打断请求让轮尽快收尾；
					// 轮后主循环读 s.in 也会拿到关闭，按协议静默退出（与假 core 同形）。
					l.sess.log("stdin EOF during turn — aborting request")
					l.cancel()
					return
				}
				msg := wire.ParseGui(sl.Text)
				switch msg.T {
				case "cancel":
					l.sess.log("cancel during turn — aborting current request")
					l.cancel()
				case "answer":
					select {
					case l.answers <- msg:
					case <-l.done:
						return
					default:
						l.sess.log("answer channel full — dropping excess answer")
					}
				case "bye":
					l.sess.log("bye during turn — will exit after this turn")
					l.mu.Lock()
					l.exitBye = true
					l.mu.Unlock()
					l.cancel()
				case "timer_cancel":
					if l.sess.timers != nil {
						l.sess.timers.cancel(msg.ID, "user")
					}
				case "job_kill":
					if l.sess.jobs != nil {
						l.sess.jobs.killByUser(msg.ID)
					}
				default:
					// prompt / workspace / hello / 未知：轮后处置（deferred）
					l.mu.Lock()
					l.deferred = append(l.deferred, sl)
					l.mu.Unlock()
				}
			case <-l.done:
				return
			}
		}
	}()
}

// stop：关 done 并等 listener 真正退出。
func (l *turnListener) stop() {
	close(l.done)
	l.wg.Wait()
}

// drain：取走轮内 deferred 的消息。
func (l *turnListener) drain() []wire.StampedLine {
	l.mu.Lock()
	defer l.mu.Unlock()
	out := l.deferred
	l.deferred = nil
	return out
}

// toolDefs：上交给模型的根代理完整工具列表（内置 + 子代理 task + MCP 扩展工具）。
// ★ plan 档（协议 v7）：只读规划——裁剪掉 write_file / edit_file / run_command 与外部 MCP。
func (s *session) toolDefs() []toolDef {
	defs := toolDefsFor(s.agents.on, 0)
	if s.inOrchestratorPlan() {
		filtered := make([]toolDef, 0, len(defs)+1)
		for _, d := range defs {
			if !isPlanBlockedTool(d.Name) {
				filtered = append(filtered, d)
			}
		}
		filtered = append(filtered, handoffToExecutorToolDef())
		return filtered
	}
	if s.permissionMode == permissionPlan {
		filtered := make([]toolDef, 0, len(defs)+1)
		for _, d := range defs {
			if !isPlanBlockedTool(d.Name) {
				filtered = append(filtered, d)
			}
		}
		filtered = append(filtered, proposePlanToolDef())
		return filtered
	}
	if s.mcp != nil {
		defs = append(defs, s.mcp.ToolDefs()...)
	}
	if s.inOrchestratorExecute() {
		defs = append(defs, requestReplanToolDef())
	}
	return defs
}

// chatLoop：LLM ⇄ 工具循环。返回是否被 cancel。
func (s *session) chatLoop(turnCtx context.Context, answerCh chan wire.GuiMsg) bool {
	defer func() { s.transientRetryHint = "" }()
	truncatedContinues := 0
	emptyRetries := 0
	execAutoContinuesConsec := 0

	for {
		if turnCtx.Err() != nil {
			return true
		}
		// ── 每一次请求前都过水位（§7.3）：单轮连续 5–15 次工具调用时，
		//    轮首那一次检查远远不够。ensure 在硬顶仍破时已发 error。
		reqMsgs, ok := s.ensureContextBudget(0)
		if !ok {
			return false
		}
		textBlocks := &streamBlocks{sess: s}
		var asstReasoning strings.Builder
		res, err := s.llm.Stream(turnCtx, reqMsgs, s.toolDefs(),
			func(content, reasoning string) {
				if reasoning != "" {
					asstReasoning.WriteString(reasoning)
				}
				textBlocks.onDelta(content, reasoning, turnCtx)
			},
			func(ev llmRetryEvent) {
				textBlocks.resetForRetry()
				asstReasoning.Reset()
				var msg string
				if ev.HadPartialOut {
					msg = fmt.Sprintf("[网络断流（%v），已丢弃不完整输出，%s 后第 %d/%d 次重连…]",
						ev.Err, formatRetryDelay(ev.Delay), ev.Attempt, ev.MaxRetries)
				} else {
					msg = fmt.Sprintf("[请求失败（%v），%s 后第 %d/%d 次重连…]",
						ev.Err, formatRetryDelay(ev.Delay), ev.Attempt, ev.MaxRetries)
				}
				s.emitNotice(msg, false)
				s.log("LLM retry %d/%d in %s (partial=%v): %v",
					ev.Attempt, ev.MaxRetries, ev.Delay, ev.HadPartialOut, ev.Err)
			})
		var calls []aggregatedCall
		var usage *chatUsage
		var finishReason string
		var reasoningSig string
		var redactedThinking []string
		if res != nil {
			calls = res.Calls
			usage = res.Usage
			finishReason = res.FinishReason
			reasoningSig = res.ReasoningSignature
			redactedThinking = res.RedactedThinking
		}
		s.transientRetryHint = ""
		textBlocks.closeAll(err == nil && turnCtx.Err() == nil)
		if usage != nil {
			s.lastUsage = usage
		}
		if err != nil {
			if turnCtx.Err() != nil {
				s.log("turn canceled by user")
				return true
			}
			// API 错误（不可重试或重试耗尽）：fatal:false + state=idle，会话继续
			s.log("LLM error: %v", err)
			s.emit(map[string]any{"t": "error", "fatal": false,
				"message": fmt.Sprintf("模型请求失败：%v", err)})
			return false
		}
		asstContent := textBlocks.assistantText.String()
		if len(calls) == 0 {
			appendAsst := func() {
				if strings.TrimSpace(asstContent) != "" {
					s.history = append(s.history, chatMessage{
						Role:      "assistant",
						Content:   asstContent,
						ModelTag:  s.activeModelTag(),
						OrchPhase: s.currentOrchPhase(),
					})
					if s.ctxWriter != nil {
						_ = s.ctxWriter.AppendMsg(contextlog.Message{
							Role: "assistant", Content: asstContent,
						})
					}
					s.recordUsageBase(usage, len(s.history), true)
				} else {
					s.recordUsageBase(usage, len(s.history), false)
				}
			}
			appendContinueUser := func(msg string) {
				s.history = append(s.history, chatMessage{Role: "user", Content: msg})
				if s.ctxWriter != nil {
					_ = s.ctxWriter.AppendMsg(contextlog.Message{Role: "user", Content: msg})
				}
			}

			// A. 输出因长度上限截断：自动续行
			if isTruncatedFinishReason(finishReason) && truncatedContinues < maxTruncatedContinues {
				truncatedContinues++
				s.log("LLM output truncated (finish=%q, calls=0, textLen=%d) — auto-continuing (%d/%d)",
					finishReason, len(asstContent), truncatedContinues, maxTruncatedContinues)
				s.emitNotice(fmt.Sprintf("[模型输出达到长度上限，正在自动续行（%d/%d）…]",
					truncatedContinues, maxTruncatedContinues), true)
				if strings.TrimSpace(asstContent) != "" {
					appendAsst()
					appendContinueUser(autoContinuePrefix +
						"你上一条输出因达到最大输出长度被截断。请紧接中断处继续完成剩余内容或直接发起下一步工具调用，不要重复已输出的内容。")
				} else {
					s.recordUsageBase(usage, len(s.history), false)
					s.transientRetryHint = "上一轮输出在思考阶段即触发最大输出长度截断，未产生有效正文或工具调用。请精简思考过程，立即给出正文答复或发起下一步工具调用。"
				}
				continue
			}

			// B. 空响应（无正文且无工具调用）：瞬态提示重试（不污染持久化历史）
			if strings.TrimSpace(asstContent) == "" {
				s.recordUsageBase(usage, len(s.history), false)
				if emptyRetries < maxEmptyResponseRetries {
					emptyRetries++
					s.log("empty LLM response (finish=%q) — auto-retrying (%d/%d)",
						finishReason, emptyRetries, maxEmptyResponseRetries)
					s.emitNotice(fmt.Sprintf("[模型返回空响应，正在自动重试（%d/%d）…]",
						emptyRetries, maxEmptyResponseRetries), true)
					if s.inOrchestratorExecute() {
						s.transientRetryHint = "上一轮响应未输出正文也未调用任何工具。请直接调用工具继续执行实施计划；若已全部完成并验证通过，请输出最终汇报；若遇阻塞请调用 request_replan。"
					} else {
						s.transientRetryHint = "上一轮响应未输出正文也未调用任何工具，请直接给出答复或调用所需工具继续完成任务。"
					}
					continue
				}
				s.emitNotice("[模型连续返回空响应，本轮已结束]", false)
				return false
			}

			hadDenial := lastToolBatchHadDenial(s.history)
			appendAsst()

			// C & D. 实施阶段防早停：未完成 todo 或口头预告“接下来我将…”时自动续行
			if s.inOrchestratorExecute() && !hadDenial &&
				execAutoContinuesConsec < orchMaxExecAutoContinues &&
				s.orch.execAutoContinuesTotal < orchMaxExecAutoContinuesTotal {
				if rem, preview := findUnfinishedExecuteTodos(s.history); rem > 0 {
					execAutoContinuesConsec++
					s.orch.execAutoContinuesTotal++
					s.log("executor stopped with %d unfinished todos (%s) — auto-continuing (%d/%d)",
						rem, preview, execAutoContinuesConsec, orchMaxExecAutoContinues)
					s.emitNotice(fmt.Sprintf("[编排器检测到仍有 %d 项待办未完成，正在驱动实施模型继续执行…]", rem), true)
					appendContinueUser(fmt.Sprintf(
						"%s待办清单中仍有 %d 项未完成（%s）。请直接调用工具继续完成剩余步骤并更新 todo_write，全部完成且验证通过后再做最终汇报；若遇阻塞请调用 request_replan 退回规划模型。",
						orchContinuePrefix, rem, preview))
					continue
				}
				if looksLikeExecutorMidTaskPause(asstContent) {
					execAutoContinuesConsec++
					s.orch.execAutoContinuesTotal++
					s.log("executor stopped with mid-task narration — auto-continuing (%d/%d)",
						execAutoContinuesConsec, orchMaxExecAutoContinues)
					s.emitNotice("[编排器检测到实施模型中途停顿，正在驱动继续执行…]", true)
					appendContinueUser(orchContinuePrefix +
						"检测到你似乎还有未完成的实施步骤但本轮未发起工具调用。请直接调用工具继续执行剩余步骤，不要仅用文字预告下一步或询问是否继续；如果全部计划步骤与验证均已彻底完成，请明确说明全部完成并总结最终结果（不要再写待执行的下一步）；若遇阻塞请调用 request_replan 退回规划模型。")
					continue
				}
			}
			return false // 模型不再发起调用 ⇒ 一轮结束
		}

		truncatedContinues = 0
		emptyRetries = 0
		execAutoContinuesConsec = 0

		// ① 追加 assistant 消息（content + tool_calls 原样回传——OpenAI 兼容
		//    协议要求后续 tool 消息能对上这些 id）
		var apiCalls []apiToolCall
		var tcLog []contextlog.ToolCall
		for i, c := range calls {
			apiCalls = append(apiCalls, apiToolCall{ID: c.ID, Type: "function",
				Index: i, Function: funcSpec{Name: c.Name, Arguments: c.Arguments}})
			tcLog = append(tcLog, contextlog.ToolCall{
				ID: c.ID, Type: "function", Index: i,
				Function: contextlog.FuncSpec{Name: c.Name, Arguments: c.Arguments},
			})
		}
		s.history = append(s.history, chatMessage{
			Role:               "assistant",
			Content:            asstContent,
			ReasoningContent:   asstReasoning.String(),
			ReasoningSignature: reasoningSig,
			RedactedThinking:   redactedThinking,
			ModelTag:           s.activeModelTag(),
			OrchPhase:          s.currentOrchPhase(),
			ToolCalls:          apiCalls,
		})
		if s.ctxWriter != nil {
			_ = s.ctxWriter.AppendMsg(contextlog.Message{
				Role: "assistant", Content: asstContent, ToolCalls: tcLog,
			})
		}
		// 基准点放在 assistant 之后、tool 结果之前：usage.CompletionTokens
		// 已经覆盖这条 assistant（含 tool_calls 参数），后面的工具结果才算“新增”。
		s.recordUsageBase(usage, len(s.history), true)

		// ② 执行（I3 只允许一个未决 ask ⇒ 串行；唯一例外是 `task` 委派，
		//    它的并发边界在 runToolCalls 里。规格 §7）
		s.runToolCalls(turnCtx, calls, answerCh)
	}
}

// runToolCalls：把一条 assistant 消息里的全部工具调用执行完。
//
// ★ 没有 `task` 调用、或子代理没开启时，就是今天那条**顺序循环**——
//
//	逐字节不变（`--agents` 关闭是回归基线的对照臂）。
//
// ★ 有 `task` 时按**三相**走，而不是「边跑边并行」。理由是 I3：
//
//	I3 只允许一个未决 ask，且 ask 之后、answer 之前**不得有任何消息**。
//	若让子代理在 ask 期间继续吐流，I3 就被破坏（GUI 会在等待回答的同时
//	不断收到缩进行——那不是"看起来乱"，是硬违规）。两条出路：
//	  (a) 给 Emit 加"静默门"写锁，ask 全程持锁 ⇒ 子代理全部阻塞在 Emit，
//	      用户的思考时间 = 整条转录冻结（可读性更差，且死锁面更大）；
//	  (b) **把 ask 全部搬到子代理启动之前**（本实现）⇒ 任何 ask 发生时
//	      都没有子代理在跑，I3 由**顺序**保证，不靠锁纪律。
//	这也是并行只发生在「同一条消息里的多个 task」上的原因——那正是
//	真正需要并行的场景（一次派三路探查）。
func (s *session) runToolCalls(turnCtx context.Context, calls []aggregatedCall, answerCh chan wire.GuiMsg) {
	s.orchBatchStartedInPlan = s.inOrchestratorPlan()
	defer func() { s.orchBatchStartedInPlan = false }()
	if !s.agents.on || !hasTaskCall(calls) {
		for _, c := range calls {
			if turnCtx.Err() != nil {
				s.markToolCancelled(c)
				continue
			}
			s.runToolCall(turnCtx, c, answerCh)
		}
		return
	}

	// 相 1：非 task 调用照原样串行（此刻还没有子代理在跑 ⇒ 它们的 ask 安全）。
	for _, c := range calls {
		if c.Name == "task" {
			continue
		}
		if turnCtx.Err() != nil {
			s.markToolCancelled(c)
			continue
		}
		s.runToolCall(turnCtx, c, answerCh)
	}

	// 相 2a：逐个 task 过权限门（委派即授权）。仍无子代理在跑。
	var delegations []*delegation
	for _, c := range calls {
		if c.Name != "task" {
			continue
		}
		if turnCtx.Err() != nil {
			s.markToolCancelled(c)
			continue
		}
		delegations = append(delegations, s.prepareDelegation(turnCtx, c, answerCh))
	}

	// 相 2b：一起启动（受 --max-agents 信号量约束）。
	var wg sync.WaitGroup
	for _, d := range delegations {
		if !d.allowed || turnCtx.Err() != nil {
			continue
		}
		wg.Add(1)
		go func(d *delegation) {
			defer wg.Done()
			s.runDelegation(turnCtx, d)
		}(d)
	}
	wg.Wait()

	// 相 3：按原顺序结算（tool_result + tool_call 收尾 + 回模型的历史）。
	for _, d := range delegations {
		s.finishDelegation(d)
	}
}

// markToolCancelled：取消后未执行的调用补一条占位 tool 消息，保持历史完整
// （否则下一轮请求会带一个没有 tool 响应的 tool_calls）。
// ★ 不发块：那个 tool_call 块在取消路径下也没有 start（本循环在 emit 之前就
//
//	退出了），凭空补一个 end 会违反 I1。
func (s *session) markToolCancelled(c aggregatedCall) {
	s.history = append(s.history, chatMessage{Role: "tool",
		ToolCallID: c.ID, Content: "（用户取消，未执行）"})
	if s.ctxWriter != nil {
		_ = s.ctxWriter.AppendMsg(contextlog.Message{
			Role: "tool", Content: "（用户取消，未执行）", ToolCallID: c.ID,
		})
	}
}

func hasTaskCall(calls []aggregatedCall) bool {
	for _, c := range calls {
		if c.Name == "task" {
			return true
		}
	}
	return false
}

// askQuestion：ask 门（§4.3 / I3）。返回「用户是否拒绝」。
//
// 从 runToolCall 里抽出来是为了 `task` 委派能复用同一道门（委派即授权 =
// 这一次确认覆盖整个子代理的只读工具面）。抽的是**整个 I3 自守块**，
// 不是"发消息那一行"——自守与该 ask 是同一条不变量的两半，分开就没人管。
//
// 问句由调用方给：普通工具走 askPrompt，委派走 delegationAskPrompt
// （后者要带授权范围，两条问题不是同一个句式）。
//
// ★ detail（2026-11-05，协议 v5 §3.6 可选字段）：结构化提案——write/edit 的
// unified diff、run/task 的作用域字段。nil = 不带该字段（消息与 v5.7 之前逐字节
// 同构；GUI 拿不到时回落问句文本）。问句仍是单行摘要，两者叠加不替代。
//
// ★ 返回 denied 而不是 allowed：取消与拒绝是两件事（取消由调用方看
// turnCtx.Err() 判定，优先级更高）。合并成 bool 会把「用户按了停止」
// 误报成「用户拒绝了该操作」，历史里那段文本会一直是错的。
func (s *session) askQuestion(turnCtx context.Context, question string,
	detail map[string]any, answerCh chan wire.GuiMsg) bool {

	askID := fmt.Sprintf("q%d", s.out.Seq())
	msg := map[string]any{"t": "ask", "id": askID, "kind": "permission",
		"question": question,
		"options": []map[string]string{
			{"key": "allow", "label": "允许"},
			{"key": "deny", "label": "拒绝"},
		},
		"default": "deny"}
	if detail != nil {
		msg["detail"] = detail
	}
	// ★ I3：ask 未答期间不得发任何消息 ⇒ 先把 job 事件门闩关上（emit 与 setPaused
	//   在 jobHub 的同一把锁上互斥，在途 flush 要么先发完、要么被挡住等 resume）。
	s.jobs.setPaused(true)
	s.timers.setPaused(true)
	s.emit(msg)
	s.setState(wire.StateWaiting)
	s.log("waiting for answer to %s (I3: no further messages)", askID)

	// I3 自守：阻塞等 answer / cancel / bye（唯一允许的例外 = usage，本实现不发）
	denied := false
waitLoop:
	for {
		select {
		case m := <-answerCh:
			if m.ID == askID {
				s.log("ask %s resolved: %s", m.ID, m.Choice)
				if m.Choice != "allow" {
					denied = true
				}
				break waitLoop
			}
			s.log("WARNING: answer for unknown ask %q (pending=%q)", m.ID, askID)
		case <-turnCtx.Done():
			s.log("cancel during waiting → cancelled")
			break waitLoop
		}
	}
	if s.st() != wire.StateRunning {
		s.setState(wire.StateRunning)
	}
	s.jobs.resume()
	return denied
}

func (s *session) askClarify(turnCtx context.Context, req askUserReq, answerCh chan wire.GuiMsg) (wire.GuiMsg, bool) {
	askID := fmt.Sprintf("q%d", s.out.Seq())
	opts := make([]map[string]any, 0, len(req.Options))
	for _, o := range req.Options {
		item := map[string]any{"key": o.Key, "label": o.Label}
		if o.Description != "" {
			item["description"] = o.Description
		}
		opts = append(opts, item)
	}
	msg := map[string]any{
		"t":           "ask",
		"id":          askID,
		"kind":        "clarify",
		"question":    req.Question,
		"options":     opts,
		"multiSelect": req.MultiSelect,
		"allowCustom": req.AllowCustom,
		"default":     "dismiss",
	}
	s.jobs.setPaused(true)
	s.timers.setPaused(true)
	s.emit(msg)
	s.setState(wire.StateWaiting)
	s.log("waiting for clarify answer to %s (I3: no further messages)", askID)

	var ans wire.GuiMsg
	canceled := false
waitLoop:
	for {
		select {
		case m := <-answerCh:
			if m.ID == askID {
				ans = m
				s.log("clarify %s resolved: choice=%q choices=%v", m.ID, m.Choice, m.Choices)
				break waitLoop
			}
			s.log("WARNING: answer for unknown ask %q (pending=%q)", m.ID, askID)
		case <-turnCtx.Done():
			s.log("cancel during clarify waiting → cancelled")
			canceled = true
			break waitLoop
		}
	}
	if s.st() != wire.StateRunning {
		s.setState(wire.StateRunning)
	}
	s.jobs.resume()
	s.timers.resume()
	return ans, canceled
}

func (s *session) askPlan(turnCtx context.Context, req proposePlanReq, opts []askUserOption, answerCh chan wire.GuiMsg) (string, wire.GuiMsg, bool) {
	askID := fmt.Sprintf("q%d", s.out.Seq())
	optList := make([]map[string]any, 0, len(opts))
	for _, o := range opts {
		item := map[string]any{"key": o.Key, "label": o.Label}
		if o.Description != "" {
			item["description"] = o.Description
		}
		optList = append(optList, item)
	}
	msg := map[string]any{
		"t":           "ask",
		"id":          askID,
		"kind":        "plan",
		"question":    req.Title,
		"plan":        req.Plan,
		"options":     optList,
		"allowCustom": true,
		"default":     "revise",
	}
	s.jobs.setPaused(true)
	s.timers.setPaused(true)
	s.emit(msg)
	s.setState(wire.StateWaiting)
	s.log("waiting for plan approval to %s (I3: no further messages)", askID)

	var ans wire.GuiMsg
	canceled := false
waitLoop:
	for {
		select {
		case m := <-answerCh:
			if m.ID == askID {
				ans = m
				s.log("plan %s resolved: choice=%q", m.ID, m.Choice)
				break waitLoop
			}
			s.log("WARNING: answer for unknown ask %q (pending=%q)", m.ID, askID)
		case <-turnCtx.Done():
			s.log("cancel during plan waiting -> cancelled")
			canceled = true
			break waitLoop
		}
	}
	if s.st() != wire.StateRunning {
		s.setState(wire.StateRunning)
	}
	s.jobs.resume()
	s.timers.resume()
	return askID, ans, canceled
}

// skipAskReason：判定本次工具调用是否可以**跳过 ask 门**（true + 一行解释）。
//
// ★ 四条独立通路，顺序 = 授权强度：
//  1. `--allow-tools` 显式名单（运行者配置，按工具名全放）；
//  2. 作业控制工具（只作用于用户已批准的那条命令，不扩大授权面）；
//  3. `--allow-readonly-commands` 下的只读命令（2026-12-05，按命令内容判）；
//  4. 权限模式 `edit` 下的写工具（协议 v7 §3.15，`.git/` 除外）。
//
// ★ 第 3/4 条是「便利过滤」不是「安全边界」：它们只决定弹不弹窗，
// 执行路径（resolveInWorkspace + L1 沙箱）一行不改。
func (s *session) skipAskReason(c aggregatedCall, argsMap map[string]any) (bool, string) {
	if s.allowTools[c.Name] {
		return true, fmt.Sprintf("tool %s allowed by --allow-tools (skipping ask)", c.Name)
	}
	// 作业控制工具不再过门：它们只作用于用户**已经批准过**的那条命令，
	// 读取输出 / 终止进程不扩大授权面（job_kill 也只认本会话自己的 job id）。
	if s.jobs != nil && s.jobs.isControlTool(c.Name) {
		return true, fmt.Sprintf("tool %s is a job control tool (skipping ask)", c.Name)
	}
	if s.timers != nil && s.timers.isControlTool(c.Name) {
		return true, fmt.Sprintf("tool %s is a timer control tool (skipping ask)", c.Name)
	}
	if s.permissionMode == permissionAuto && c.Name == "schedule_timer" {
		return true, "tool schedule_timer auto-allowed (permission=auto)"
	}
	if s.autoReadOnlyCmds && c.Name == "run_command" {
		if cmd, _ := argsMap["command"].(string); cmd != "" {
			if ok, why := classifyReadOnlyCommand(cmd); ok {
				return true, fmt.Sprintf("run_command auto-allowed (readonly: %s): %s", why, cmd)
			}
		}
	}
	// 待办清单（2026-12-05）：与作业控制同族 —— 它只影响**界面显示**，
	// 不写盘、不执行任何命令、不扩大授权面。因此 `--allow-tools=`（全 ask）
	// 时依然免门；它也没进 `--allow-tools` 默认名单——「按工具名豁免」与
	// 「本来就不需要授权」是两件事，后者不该靠前者表达。
	if c.Name == "todo_write" {
		return true, "tool todo_write is display-only (skipping ask)"
	}
	if isMemoryReadTool(c.Name) {
		return true, fmt.Sprintf("tool %s is read-only workspace memory (skipping ask)", c.Name)
	}
	if (s.permissionMode == permissionEdit || s.permissionMode == permissionAuto) && isMemoryWriteTool(c.Name) {
		return true, fmt.Sprintf("tool %s auto-allowed (permission=%s)", c.Name, s.permissionMode)
	}
	// 权限模式 edit / auto（协议 v7 §3.15）：放行工作区内非 `.git/` 的写工具。
	// ★ 顺序在只读命令之后、askQuestion 之前：edit 不放行命令；auto 在 L1 就绪 +
	//   工作区 cwd + 非破坏性命令时放行 run_command（MCP 永远不自动放行）。
	if (s.permissionMode == permissionEdit || s.permissionMode == permissionAuto) &&
		(c.Name == "write_file" || c.Name == "edit_file") {
		if p, _ := argsMap["path"].(string); p != "" && !isProtectedWritePath(s.cwd, p) {
			return true, fmt.Sprintf("tool %s auto-allowed (permission=%s): %s", c.Name, s.permissionMode, p)
		}
	}
	if s.permissionMode == permissionAuto && c.Name == "run_command" {
		if ok, _ := autoSandboxReady(); ok {
			if _, err := resolveCommandCwd(argsMap, s.cwd); err == nil {
				if cmd, _ := argsMap["command"].(string); cmd != "" {
					if bad, _ := isDestructiveCommand(cmd); !bad {
						return true, fmt.Sprintf("run_command auto-allowed (permission=auto): %s", cmd)
					}
				}
			}
		}
	}
	return false, ""
}

// runToolCall：一次真实工具调用的完整协议链：
// tool_call 块 → ask 门（§4.3）→ 执行 → tool_result 块 → tool_call 收尾 → 回模型。
func (s *session) runToolCall(turnCtx context.Context, c aggregatedCall, answerCh chan wire.GuiMsg) {
	argsMap := parseArgs(c.Arguments)
	callID := s.nextBlockID()
	s.emit(map[string]any{"t": "block_start", "id": callID,
		"kind": "tool_call", "name": c.Name, "args": argsMap})

	// ★ A4 统一闸门：参数只能是合法 JSON object（空串 = 无参调用）。
	//   旧实现三协议处置不一（chat/responses 塞 _invalid_json、anthropic 直接 {}），
	//   半截流下 MCP 工具会被无参转发、写类工具拿到空参数——统一成
	//   「不可解析 ⇒ 不执行，把解析错误作为工具观察回给模型」。
	if raw, bad := badToolArguments(c.Arguments); bad {
		s.log("tool %s rejected: arguments are not a valid JSON object (len=%d)", c.Name, len(c.Arguments))
		out := "工具参数不是合法 JSON 对象，已拒绝执行。原始参数（可能因流截断而不完整）：" + raw
		resultID := s.nextBlockID()
		s.emit(map[string]any{"t": "block_start", "id": resultID,
			"kind": "tool_result", "for": callID})
		s.emit(map[string]any{"t": "delta", "id": resultID, "text": out})
		s.emit(map[string]any{"t": "block_end", "id": resultID, "ok": false})
		s.emit(map[string]any{"t": "block_end", "id": callID, "ok": false, "summary": "参数无效"})
		s.history = append(s.history, chatMessage{Role: "tool", ToolCallID: c.ID, Content: out})
		if s.ctxWriter != nil {
			_ = s.ctxWriter.AppendMsg(contextlog.Message{Role: "tool", Content: out, ToolCallID: c.ID})
		}
		return
	}

	if c.Name == "ask_user" {
		var res toolResult
		var summary string
		req, err := parseAskUserArgs(argsMap)
		if err != nil {
			res = toolResult{OK: false, Output: "ask_user 参数无效：" + err.Error()}
			summary = "参数无效"
		} else {
			ans, canceled := s.askClarify(turnCtx, req, answerCh)
			if canceled || turnCtx.Err() != nil {
				res = toolResult{OK: false, Output: "（用户取消）"}
				summary = "已取消"
			} else {
				res, summary = formatAskUserResult(req, ans)
			}
		}
		resultID := s.nextBlockID()
		s.emit(map[string]any{"t": "block_start", "id": resultID,
			"kind": "tool_result", "for": callID})
		s.emit(map[string]any{"t": "delta", "id": resultID, "text": res.Output})
		s.emit(map[string]any{"t": "block_end", "id": resultID, "ok": res.OK})
		s.emit(map[string]any{"t": "block_end", "id": callID, "ok": res.OK, "summary": summary})
		s.history = append(s.history, chatMessage{Role: "tool",
			ToolCallID: c.ID, Content: res.Output})
		if s.ctxWriter != nil {
			_ = s.ctxWriter.AppendMsg(contextlog.Message{Role: "tool", Content: res.Output, ToolCallID: c.ID})
		}
		return
	}

	if c.Name == "propose_plan" {
		var res toolResult
		var summary string
		if s.permissionMode != permissionPlan {
			res = toolResult{
				OK:     false,
				Output: fmt.Sprintf("propose_plan 仅在只读规划模式（plan）下可用（当前为 %s 模式，可直接执行）", s.permissionMode),
			}
			summary = "模式不符"
		} else if req, err := parseProposePlanArgs(argsMap); err != nil {
			res = toolResult{OK: false, Output: "propose_plan 参数无效：" + err.Error()}
			summary = "参数无效"
		} else {
			autoOK, _ := autoSandboxReady()
			opts := buildProposePlanOptions(req.RecommendedMode, autoOK)
			askID, ans, canceled := s.askPlan(turnCtx, req, opts, answerCh)
			if canceled || turnCtx.Err() != nil {
				res = toolResult{OK: false, Output: "（用户取消）"}
				summary = "已取消"
			} else if targetMode, approved := resolvePlanApprovalMode(ans.Choice); approved {
				if targetMode == permissionAuto {
					if ok, why := autoSandboxReady(); !ok {
						res = toolResult{OK: false, Output: "无法切换到 auto 模式：" + why + "。当前仍处于 plan 模式，请改选 edit 或 ask。"}
						summary = "切换失败"
					} else {
						s.permissionMode = targetMode
						s.toolDefsEstOK = false
						s.invalidateUsageBase()
						s.emit(map[string]any{"t": "mode", "id": "plan-" + askID, "askId": askID, "ok": true, "mode": targetMode})
						res, summary = formatProposePlanResult(true, targetMode, ans)
					}
				} else {
					s.permissionMode = targetMode
					s.toolDefsEstOK = false
					s.invalidateUsageBase()
					s.emit(map[string]any{"t": "mode", "id": "plan-" + askID, "askId": askID, "ok": true, "mode": targetMode})
					res, summary = formatProposePlanResult(true, targetMode, ans)
				}
			} else {
				res, summary = formatProposePlanResult(false, "", ans)
			}
		}
		resultID := s.nextBlockID()
		s.emit(map[string]any{"t": "block_start", "id": resultID,
			"kind": "tool_result", "for": callID})
		s.emit(map[string]any{"t": "delta", "id": resultID, "text": res.Output})
		s.emit(map[string]any{"t": "block_end", "id": resultID, "ok": res.OK})
		s.emit(map[string]any{"t": "block_end", "id": callID, "ok": res.OK, "summary": summary})
		s.history = append(s.history, chatMessage{Role: "tool",
			ToolCallID: c.ID, Content: res.Output})
		if s.ctxWriter != nil {
			_ = s.ctxWriter.AppendMsg(contextlog.Message{Role: "tool", Content: res.Output, ToolCallID: c.ID})
		}
		return
	}

	if c.Name == "handoff_to_executor" {
		var res toolResult
		var summary string
		if !s.inOrchestratorPlan() {
			res = toolResult{
				OK:     false,
				Output: "handoff_to_executor 仅在双模型编排器的规划阶段（plan）下可用。",
			}
			summary = "阶段不符"
		} else if s.orch.handoffCount >= s.orch.maxHandoffs {
			res = toolResult{
				OK:     false,
				Output: fmt.Sprintf("本回合阶段交接次数已达上限（%d 次），请直接向用户总结当前结果或说明阻塞。", s.orch.maxHandoffs),
			}
			summary = "交接达上限"
		} else if req, err := parseHandoffArgs(argsMap); err != nil {
			res = toolResult{OK: false, Output: "handoff_to_executor 参数无效：" + err.Error()}
			summary = "参数无效"
		} else {
			needApproval := s.orch.approval == orchApprovalAsk || req.RequireApproval || s.permissionMode == permissionPlan
			if needApproval {
				autoOK, _ := autoSandboxReady()
				opts := buildProposePlanOptions(req.RecommendedMode, autoOK)
				askID, ans, canceled := s.askPlan(turnCtx, proposePlanReq{
					Title:           req.Title,
					Plan:            req.Plan,
					RecommendedMode: req.RecommendedMode,
				}, opts, answerCh)
				if canceled || turnCtx.Err() != nil {
					res = toolResult{OK: false, Output: "（用户取消）"}
					summary = "已取消"
				} else if targetMode, approved := resolvePlanApprovalMode(ans.Choice); approved {
					if targetMode == permissionAuto {
						if ok, why := autoSandboxReady(); !ok {
							res = toolResult{OK: false, Output: "无法切换到 auto 模式：" + why + "。当前仍处于规划阶段，请改选 edit 或 ask。"}
							summary = "切换失败"
						} else {
							if s.permissionMode != targetMode {
								s.permissionMode = targetMode
								s.emit(map[string]any{"t": "mode", "id": "plan-" + askID, "askId": askID, "ok": true, "mode": targetMode})
							}
							s.orch.handoffCount++
							s.switchOrchestratorPhase(orchPhaseExecute, req.Title)
							res = toolResult{OK: true, Output: fmt.Sprintf("[已进入实施阶段（Executor）] 用户已批准实施计划（权限模式：%s），当前由你（实施模型 %s）接管执行。请立即调用工具连续完成全部计划步骤与验证，全部完成后再向用户汇报；若遇阻塞请调用 request_replan 退回规划模型。", targetMode, s.activeCfg.Model)}
							summary = "已交接实施"
						}
					} else {
						if s.permissionMode != targetMode {
							s.permissionMode = targetMode
							s.emit(map[string]any{"t": "mode", "id": "plan-" + askID, "askId": askID, "ok": true, "mode": targetMode})
						}
						s.orch.handoffCount++
						s.switchOrchestratorPhase(orchPhaseExecute, req.Title)
						res = toolResult{OK: true, Output: fmt.Sprintf("[已进入实施阶段（Executor）] 用户已批准实施计划（权限模式：%s），当前由你（实施模型 %s）接管执行。请立即调用工具连续完成全部计划步骤与验证，全部完成后再向用户汇报；若遇阻塞请调用 request_replan 退回规划模型。", targetMode, s.activeCfg.Model)}
						summary = "已交接实施"
					}
				} else {
					res, summary = formatProposePlanResult(false, "", ans)
				}
			} else {
				s.orch.handoffCount++
				s.switchOrchestratorPhase(orchPhaseExecute, req.Title)
				res = toolResult{OK: true, Output: fmt.Sprintf("[已进入实施阶段（Executor）] 计划已交接，当前由你（实施模型 %s）接管执行。请立即调用工具连续完成全部计划步骤与验证，全部完成后再向用户汇报；若遇前置假设不成立或连续两次验证失败，请调用 request_replan 退回规划模型。", s.activeCfg.Model)}
				summary = "已交接实施"
			}
		}
		resultID := s.nextBlockID()
		s.emit(map[string]any{"t": "block_start", "id": resultID, "kind": "tool_result", "for": callID})
		s.emit(map[string]any{"t": "delta", "id": resultID, "text": res.Output})
		s.emit(map[string]any{"t": "block_end", "id": resultID, "ok": res.OK})
		s.emit(map[string]any{"t": "block_end", "id": callID, "ok": res.OK, "summary": summary})
		s.history = append(s.history, chatMessage{Role: "tool", ToolCallID: c.ID, Content: res.Output})
		if s.ctxWriter != nil {
			_ = s.ctxWriter.AppendMsg(contextlog.Message{Role: "tool", Content: res.Output, ToolCallID: c.ID})
		}
		return
	}

	if c.Name == "request_replan" {
		var res toolResult
		var summary string
		if !s.inOrchestratorExecute() {
			msg := "request_replan 仅在双模型编排器的实施阶段（execute）下可用。"
			if s.inOrchestratorPlan() {
				msg = "你当前处于规划阶段（Planner），本身就是规划模型，无需调用 request_replan；如需交接给实施模型请调用 handoff_to_executor。"
			}
			res = toolResult{
				OK:     false,
				Output: msg,
			}
			summary = "阶段不符"
		} else if s.orch.handoffCount >= s.orch.maxHandoffs {
			res = toolResult{
				OK:     false,
				Output: fmt.Sprintf("本回合阶段交接次数已达上限（%d 次），无法继续退回重规划，请向用户说明当前进展与阻塞。", s.orch.maxHandoffs),
			}
			summary = "交接达上限"
		} else if req, err := parseReplanArgs(argsMap); err != nil {
			res = toolResult{OK: false, Output: "request_replan 参数无效：" + err.Error()}
			summary = "参数无效"
		} else {
			s.orch.handoffCount++
			s.switchOrchestratorPhase(orchPhasePlan, req.Reason)
			var sb strings.Builder
			fmt.Fprintf(&sb, "[已切回规划阶段（Planner）] 实施模型已将任务退回给你（规划模型 %s，只读权限）复核。\n原因：%s", s.activeCfg.Model, req.Reason)
			if req.Completed != "" {
				sb.WriteString("\n已完成：")
				sb.WriteString(req.Completed)
			}
			if req.Blocker != "" {
				sb.WriteString("\n阻塞：")
				sb.WriteString(req.Blocker)
			}
			sb.WriteString("\n请复核现状并给出修订后的方案，随后调用 handoff_to_executor 重新交接，或直接向用户说明结论。")
			res = toolResult{OK: true, Output: sb.String()}
			summary = "已退回规划"
		}
		resultID := s.nextBlockID()
		s.emit(map[string]any{"t": "block_start", "id": resultID, "kind": "tool_result", "for": callID})
		s.emit(map[string]any{"t": "delta", "id": resultID, "text": res.Output})
		s.emit(map[string]any{"t": "block_end", "id": resultID, "ok": res.OK})
		s.emit(map[string]any{"t": "block_end", "id": callID, "ok": res.OK, "summary": summary})
		s.history = append(s.history, chatMessage{Role: "tool", ToolCallID: c.ID, Content: res.Output})
		if s.ctxWriter != nil {
			_ = s.ctxWriter.AppendMsg(contextlog.Message{Role: "tool", Content: res.Output, ToolCallID: c.ID})
		}
		return
	}

	inOrchPlan := s.inOrchestratorPlan() || s.orchBatchStartedInPlan
	planBlocked := (s.permissionMode == permissionPlan || inOrchPlan) && isPlanBlockedTool(c.Name)
	if !planBlocked && c.Name == "web_fetch" {
		if _, preErr := parseWebFetchArgs(argsMap); preErr != nil {
			res := toolResult{OK: false, Output: "web_fetch 拒绝执行：" + preErr.Error()}
			resultID := s.nextBlockID()
			s.emit(map[string]any{"t": "block_start", "id": resultID,
				"kind": "tool_result", "for": callID})
			s.emit(map[string]any{"t": "delta", "id": resultID, "text": res.Output})
			s.emit(map[string]any{"t": "block_end", "id": resultID, "ok": false})
			s.emit(map[string]any{"t": "block_end", "id": callID, "ok": false, "summary": "已拦截"})
			s.history = append(s.history, chatMessage{Role: "tool",
				ToolCallID: c.ID, Content: res.Output})
			if s.ctxWriter != nil {
				_ = s.ctxWriter.AppendMsg(contextlog.Message{Role: "tool", Content: res.Output, ToolCallID: c.ID})
			}
			return
		}
	}
	denied := false
	autoAllowed := false
	if !planBlocked {
		if skip, why := s.skipAskReason(c, argsMap); skip {
			s.log("%s", why)
			autoAllowed = true
		} else {
			// ★ detail 在问句之前组装（2026-11-05）：write_file 要读**批准前**的磁盘
			//   内容算 diff（diff.go）——只读，安全；执行仍在门后。
			// MCP 工具：先查 hub 把压缩名还原成（服务名, 真实工具名），问句与提案卡
			// 共用这一次查询（mcp.go Lookup）——给人看的必须是配置里的真名。
			var mcpRef *mcpToolRef
			if strings.HasPrefix(c.Name, "mcp__") {
				if server, orig, ok := s.mcp.Lookup(c.Name); ok {
					mcpRef = &mcpToolRef{serverName: server, origName: orig}
				}
			}
			denied = s.askQuestion(turnCtx, askPrompt(c.Name, argsMap, c.Arguments, mcpRef),
				askDetail(c.Name, argsMap, s.cwd, mcpRef), answerCh)
		}
	}

	var res toolResult
	switch {
	case planBlocked:
		s.log("tool %s blocked by permission=plan", c.Name)
		if inOrchPlan {
			res = toolResult{OK: false, Output: "当前处于双模型编排的规划阶段（Planner），你是规划模型而非实施模型，已禁止直接写入、执行命令与调用外部 MCP 工具；请调研完成后调用 handoff_to_executor 将实施计划交接给实施模型（Executor）执行。"}
		} else {
			res = toolResult{OK: false, Output: "当前处于只读规划模式（plan），已禁止写入、命令与外部 MCP 工具；请先给出方案，或请用户切换到 ask / edit / auto 后再执行。"}
		}
	case turnCtx.Err() != nil:
		res = toolResult{OK: false, Output: "（用户取消）"}
	case denied:
		res = toolResult{OK: false, Output: "用户拒绝了该操作。"}
	default:
		var preSnap *stagedSnapshot
		var preSnaps []*stagedSnapshot
		if c.Name == "write_file" || c.Name == "edit_file" {
			if p, _ := argsMap["path"].(string); p != "" {
				preSnap = s.checkpoints.preparePreWrite(p)
			}
		} else if isMemoryWriteTool(c.Name) {
			if slug := strings.TrimSpace(toString(argsMap["slug"])); memory.ValidateSlug(slug) == nil {
				if sn := s.checkpoints.preparePreWrite(filepath.ToSlash(filepath.Join(".ecdi", "memory", "topics", slug+".md"))); sn != nil {
					preSnaps = append(preSnaps, sn)
				}
			}
			if sn := s.checkpoints.preparePreWrite(filepath.ToSlash(filepath.Join(".ecdi", "memory", "MEMORY.md"))); sn != nil {
				preSnaps = append(preSnaps, sn)
			}
		}
		res = s.execTool(turnCtx, c.Name, argsMap, callID)
		s.log("tool %s executed: ok=%v len=%d", c.Name, res.OK, len(res.Output))
		if res.OK && preSnap != nil {
			s.checkpoints.recordPreWrite(preSnap)
		}
		if res.OK && len(preSnaps) > 0 {
			for _, sn := range preSnaps {
				s.checkpoints.recordPreWrite(sn)
			}
		}
		if res.OK && isMemoryWriteTool(c.Name) {
			s.loadMemories()
			s.invalidateUsageBase()
			s.emitMemories()
			if autoAllowed {
				slug := strings.TrimSpace(toString(argsMap["slug"]))
				if c.Name == "memory_save" {
					s.emitNotice(fmt.Sprintf("[记忆已自动写入] topics/%s.md — %s", slug, clipRunes(strings.TrimSpace(toString(argsMap["summary"])), 80)), true)
				} else if c.Name == "memory_delete" {
					s.emitNotice(fmt.Sprintf("[记忆已自动删除] topics/%s.md", slug), true)
				}
			}
		} else if p, _ := argsMap["path"].(string); res.OK && (c.Name == "write_file" || c.Name == "edit_file") && s.isWorkspaceMemoryPath(p) {
			s.loadMemories()
			s.invalidateUsageBase()
			s.emitMemories()
		}
	}

	// tool_result 块（I7：必须带 for 指向已存在的 tool_call）
	resultID := s.nextBlockID()
	s.emit(map[string]any{"t": "block_start", "id": resultID,
		"kind": "tool_result", "for": callID})
	s.emit(map[string]any{"t": "delta", "id": resultID, "text": res.Output})
	s.emit(map[string]any{"t": "block_end", "id": resultID, "ok": res.OK})

	// tool_call 收尾（REQ-02：GUI 的工具卡标题用 block_end.summary 更新）
	summary := "已执行"
	if planBlocked {
		summary = "规划模式拦截"
	} else if denied {
		summary = "用户拒绝"
	} else if turnCtx.Err() != nil {
		summary = "已取消"
	} else if !res.OK {
		summary = "执行失败"
	}
	s.emit(map[string]any{"t": "block_end", "id": callID, "ok": res.OK, "summary": summary})

	// MCP 运行期事件要**说出来**：服务退出 / 自动重启成功或失败，各一条 system 块
	// （与「上下文压缩失败」同一处置）。不说的话，用户看到的是「工具反复失败」，
	// 而真相可能是子进程没了、这一次已经悄悄换了一个新的。
	s.emitMCPNotices()

	// 结果回模型（GUI 渲染与模型输入同一份文本，§4.4；图片载荷仅驻内存，不落 .context.jsonl）
	s.history = append(s.history, chatMessage{Role: "tool",
		ToolCallID: c.ID, Content: res.Output, Images: res.Images})
	if s.ctxWriter != nil {
		_ = s.ctxWriter.AppendMsg(contextlog.Message{Role: "tool", Content: res.Output, ToolCallID: c.ID})
	}
}

// execTool：内置分发 / MCP 路由的**唯一**入口。
//
// ★ 必须看 CallTool 的 `handled`（2026-11-05 评审修）：`HasTool` 与 `CallTool`
//
//	是两次独立加锁，中间被 `hub.Close()` 清表（bye / EOF 路径）时，旧写法
//	`res, _ =` 会拿到零值 toolResult ⇒ 发出一条**空输出、ok=false** 的
//	tool_result 进 history，模型看到的是空字符串而不是「未知工具」。
func (s *session) execTool(ctx context.Context, name string, args map[string]any, callID string) toolResult {
	if s.mcp != nil {
		if r, handled := s.mcp.CallTool(ctx, name, args); handled {
			return r
		}
	}
	return executeToolWithRuntime(ctx, name, args, s.cwd, s.jobs, s.timers, callID)
}

// emitMCPNotices：把 MCP 运行期事件（服务退出 / 自动重启成功或失败）发成
// system 块。取走即清（hub 侧幂等），所以同一次事件只说一次；nil hub 什么都不做。
//
// ★ ok = 事件的**结果**：重启成功是 true（GUI 用同一套 system 行渲染，不加新 kind）。
func (s *session) emitMCPNotices() {
	if s.mcp == nil {
		return
	}
	for _, note := range s.mcp.TakeNotices() {
		nid := s.nextBlockID()
		s.emit(map[string]any{"t": "block_start", "id": nid, "kind": "system", "text": note.Text})
		s.emit(map[string]any{"t": "block_end", "id": nid, "ok": note.OK})
		s.log("mcp: %s", note.Text)
	}
}

// onMCPStatusChange：hub 状态快照变更（respawn 重注册 / list_changed 重拉 /
// 工作区重发现）的回调——发 t:"mcp" 让 GUI 卡片跟手。hub goroutine 也会进来，
// wire.Out 自带锁 ⇒ 线程安全；字段内容见 emitMCPStatus。
func (s *session) onMCPStatusChange() {
	s.emitMCPStatus()
}

// emitMCPStatus：把当前 MCP 状态快照平铺成 t:"mcp" 消息（协议 §3.10，v6 增补）。
// 语义是「**当前**状态，权威覆盖」——GUI 收到即以它重建检视栏卡与副标；空载荷
// （无任何证据字段）= 现在没有 MCP，GUI 收卡。hello.mcp 仍是启动期快照，不动。
func (s *session) emitMCPStatus() {
	if s.mcp == nil {
		return
	}
	st := s.mcp.Status()
	if st.Services == nil {
		st.Services = []mcpServerStatus{}
	}
	if st.Failed == nil {
		st.Failed = []mcpFailureStatus{}
	}
	m := map[string]any{"t": "mcp",
		"services": st.Services, "failed": st.Failed, "disabled": st.Disabled}
	if st.Source != "" {
		m["source"] = st.Source
	}
	if st.Config != "" {
		m["config"] = st.Config
	}
	if st.Problem != "" {
		m["problem"] = st.Problem
	}
	s.emit(m)
	s.log("mcp: status update (%d services, %d failed, %d disabled)",
		len(st.Services), len(st.Failed), st.Disabled)
}

// rebuildMCPHubForWorkspace：工作区切换后的 MCP 重发现（2026-11-07，idle 门后）。
// mcp.json 是项目级配置：切走不重发现 = 旧工作区的服务变幽灵工具、新工作区的
// mcp.json 被无视。旧 hub 先 Close（子进程树/连接/通知流全撤），再走与启动
// **同一条** NewMCPHub 链；结果无论好坏都发 t:"mcp"，且新旧任何一侧有证据时
// 发 system 块——「换了工作区之后 MCP 变成什么样」必须在界面上看得见；
// 两头都从没配过 MCP 的会话则一个字都不说（没有可说的变化）。
func (s *session) rebuildMCPHubForWorkspace() {
	if !s.mcpAutoDiscovery {
		return // script 离线演示：切工作区也不自动拉起第三方 server
	}
	oldHadEvidence := s.mcp != nil && s.mcp.Status().hasEvidence()
	if s.mcp != nil {
		s.mcp.Close()
	}
	hub, err := NewMCPHub(s.mcpConfigPath, s.cwd, s.mcpTimeout)
	if hub != nil {
		hub.onStatusChange = s.onMCPStatusChange
		s.mcp = hub
	}
	s.toolDefsEstOK = false
	if s.mcp == nil {
		return
	}
	st := s.mcp.Status()
	newHasEvidence := st.hasEvidence()
	if !oldHadEvidence && !newHasEvidence {
		return
	}
	switch {
	case err != nil || st.Problem != "":
		s.emitNotice(fmt.Sprintf("[MCP] 工作区已切换：配置读取失败（%s）：%s",
			st.Config, st.Problem), false)
	case len(st.Services) == 0 && len(st.Failed) == 0 && st.Disabled == 0:
		s.emitNotice("[MCP] 工作区已切换：新工作区没有 mcp.json，外部工具已清空", false)
	default:
		tools := 0
		for _, svc := range st.Services {
			tools += svc.Tools
		}
		s.emitNotice(fmt.Sprintf("[MCP] 工作区已切换：按新工作区重发现（%s：%d 个服务 %d 个工具）",
			st.Config, len(st.Services), tools), true)
	}
	s.emitMCPStatus()
}

// handleMCPReload：响应 GUI 的 mcp_reload 请求，在 idle 态热重载 MCP 配置并推送最新 t:"mcp"。
func (s *session) handleMCPReload(msg wire.GuiMsg, arrived wire.State) {
	s.log("mcp_reload request: id=%q (arrived=%s)", msg.ID, arrived)
	if arrived != wire.StateIdle {
		s.emit(map[string]any{"t": "error", "fatal": false,
			"message": fmt.Sprintf("请求到达时状态是 %s，MCP 重载只在 idle 受理", arrived)})
		return
	}
	if s.pendingWs != nil {
		s.emit(map[string]any{"t": "error", "fatal": false,
			"message": "工作区请求未决，暂不可重载 MCP"})
		return
	}
	if !s.mcpAutoDiscovery {
		s.emitNotice("[MCP] 当前为脚本演示模式，未启用 MCP 重载", false)
		return
	}
	if s.mcp != nil {
		s.mcp.Close()
	}
	hub, err := NewMCPHub(s.mcpConfigPath, s.cwd, s.mcpTimeout)
	if hub != nil {
		hub.onStatusChange = s.onMCPStatusChange
		s.mcp = hub
	}
	s.toolDefsEstOK = false
	s.invalidateUsageBase()
	if s.mcp == nil {
		return
	}
	st := s.mcp.Status()
	switch {
	case err != nil || st.Problem != "":
		s.emitNotice(fmt.Sprintf("[MCP] 已重载：配置读取失败（%s）：%s",
			st.Config, st.Problem), false)
	case len(st.Services) == 0 && len(st.Failed) == 0 && st.Disabled == 0:
		s.emitNotice("[MCP] 已重载：未发现可用配置，外部工具已清空", true)
	default:
		tools := 0
		for _, svc := range st.Services {
			tools += svc.Tools
		}
		summary := fmt.Sprintf("[MCP] 已重载：%s（%d 个服务 / %d 个工具", st.Config, len(st.Services), tools)
		if len(st.Failed) > 0 {
			summary += fmt.Sprintf("，%d 个失败", len(st.Failed))
		}
		if st.Disabled > 0 {
			summary += fmt.Sprintf("，%d 个禁用", st.Disabled)
		}
		summary += "）"
		s.emitNotice(summary, len(st.Failed) == 0)
		for _, f := range st.Failed {
			s.emitNotice(fmt.Sprintf("[MCP] 服务 %s 启动失败：%s（本次未启用）", f.Name, f.Error), false)
		}
	}
	s.emitMCPStatus()
}

// ── L2 防爆：估算、折叠、预算压缩（docs/session-persistence-decisions.md §7.3）──

// estimateChatMessage = 单条请求消息的保守 token 估算（与 contextlog 同口径）。
func estimateChatMessage(m chatMessage) int {
	n := contextlog.MessageOverheadTokens +
		contextlog.EstimateStringTokens(m.Content) +
		contextlog.EstimateStringTokens(m.ToolCallID)
	for _, tc := range m.ToolCalls {
		n += contextlog.MessageOverheadTokens +
			contextlog.EstimateStringTokens(tc.ID) +
			contextlog.EstimateStringTokens(tc.Function.Name) +
			contextlog.EstimateStringTokens(tc.Function.Arguments)
	}
	for _, img := range m.Images {
		n += estimateImageTokens(img)
	}
	return n
}

func estimateChatMessages(msgs []chatMessage) int {
	total := 0
	for _, m := range msgs {
		total += estimateChatMessage(m)
	}
	return total
}

// toolDefsTokens：tools 数组的估算（工具 schema 也是 prompt 的一部分）。
// 同一会话内工具表不变，缓存一次即可。
func (s *session) toolDefsTokens() int {
	if s.toolDefsEstOK {
		return s.toolDefsEst
	}
	defs := s.toolDefs()
	n := 0
	if len(defs) > 0 {
		if b, err := json.Marshal(defs); err == nil {
			n = contextlog.EstimateStringTokens(string(b))
		}
	}
	s.toolDefsEst = n
	s.toolDefsEstOK = true
	return n
}

// outputReserve = 必须为请求体 max_tokens 预留的窗口。
// 只在配置合理（0 < maxOutput < ctx/2）时预留；否则视为配置异常，不拿它算硬顶。
func (s *session) outputReserve() int {
	if s.ctxCapacity <= 0 || s.maxOutput <= 0 || s.maxOutput >= s.ctxCapacity/2 {
		return 0
	}
	return s.maxOutput
}

// hardCap = 允许发送的 prompt token 上限；留 2% 给估算误差。
func (s *session) hardCap() int {
	if s.ctxCapacity <= 0 {
		return 0
	}
	margin := int(float64(s.ctxCapacity) * contextMarginRatio)
	cap := s.ctxCapacity - s.outputReserve() - margin
	if cap < 0 {
		cap = 0
	}
	return cap
}

// compressTrigger = Stage 2 软触发线。
// ★ 必须和 hardCap 取小：100k 窗口 + 32k max_tokens 时硬顶只有 68k，
//
//	若还按 85%×100k = 85k 触发，请求会先 400。
func (s *session) compressTrigger() int {
	if s.ctxCapacity <= 0 {
		return 0
	}
	trigger := int(float64(s.ctxCapacity) * contextlog.CompressThresholdRatio)
	if h := int(float64(s.hardCap()) * 0.90); h < trigger {
		trigger = h
	}
	return trigger
}

func (s *session) compressAllowed() bool {
	return s.lastCompressTurn == 0 || s.turn-s.lastCompressTurn >= 2
}

func (s *session) currentMaskTier() int {
	if !s.maskOn || s.maskKeep <= 0 {
		return 0
	}
	return s.maskKeep
}

func (s *session) invalidateUsageBase() { s.usageBaseValid = false }

// recordUsageBase：把“上一次请求的视图基准”记下来，供下次估算取下限。
// includeCompletion：assistant 消息（含 tool_calls）是否已追加进 history；
// 已追加则 completion 覆盖它，否则只算 prompt（最终回答未落历史时）。
func (s *session) recordUsageBase(u *chatUsage, historyLen int, includeCompletion bool) {
	if u == nil {
		return
	}
	base := u.PromptTokens
	if includeCompletion {
		base += u.CompletionTokens
	}
	s.usageBaseTokens = base
	s.usageBaseLen = historyLen
	s.usageBaseTier = s.currentMaskTier()
	s.usageBaseValid = true
}

// estimateRequest：渲染后请求的保守 token 估算。
// 扫描视图是主判据（视图变化时不会拿旧锚点算错）；API usage 锚点只在
// **同一视图**下作为下限校准（provider 的真实 tokenizer 通常比估算大）。
func (s *session) estimateRequest(msgs []chatMessage) int {
	total := estimateChatMessages(msgs) + s.toolDefsTokens()
	if s.usageBaseValid && s.usageBaseTier == s.currentMaskTier() &&
		s.usageBaseLen >= 0 && s.usageBaseLen <= len(s.history) {
		anchored := s.usageBaseTokens
		for _, m := range s.history[s.usageBaseLen:] {
			anchored += estimateChatMessage(m)
		}
		if anchored > total {
			total = anchored
		}
	}
	return total
}

// historyToolPayloadBytes：未折叠的工具载荷总量（含最近 K 条）。
func historyToolPayloadBytes(history []chatMessage) int {
	total := 0
	for _, m := range history {
		if m.Role == "tool" {
			total += len(m.Content)
			for _, img := range m.Images {
				total += len(img.Base64Data)
			}
		} else if m.Role == "user" {
			for _, img := range m.Images {
				total += len(img.Base64Data)
			}
		}
		for _, tc := range m.ToolCalls {
			total += len(tc.Function.Arguments)
		}
	}
	return total
}

type maskStats struct {
	ToolResults int
	ToolArgs    int
	BytesSaved  int
}

// maskHistory 返回请求视图：消息条数/顺序不变，只把较早的大工具载荷折叠。
// ★ 纯函数：不改 history；ToolCalls 切片先拷贝再改写，避免别名污染。
func maskHistory(history []chatMessage, keepRecent int) ([]chatMessage, maskStats) {
	var stats maskStats
	if len(history) == 0 || keepRecent <= 0 {
		return history, stats
	}
	keep := map[string]bool{}
	kept := 0
	for i := len(history) - 1; i >= 0 && kept < keepRecent; i-- {
		if history[i].Role == "tool" {
			keep[history[i].ToolCallID] = true
			kept++
		}
	}
	// ★ 保护最后一条 todo_write：Stage 1 折叠旧工具参数时不能把当前生效的待办清单折成摘要，
	//   否则长任务中途模型会忘记自己列过的步骤。
	for i := len(history) - 1; i >= 0; i-- {
		foundTodo := false
		for j := len(history[i].ToolCalls) - 1; j >= 0; j-- {
			if history[i].ToolCalls[j].Function.Name == "todo_write" {
				keep[history[i].ToolCalls[j].ID] = true
				foundTodo = true
				break
			}
		}
		if foundTodo {
			break
		}
	}
	// ★ 保护最后一条 handoff_to_executor：避免折叠把当前实施计划裁剪掉。
	for i := len(history) - 1; i >= 0; i-- {
		foundHandoff := false
		for j := len(history[i].ToolCalls) - 1; j >= 0; j-- {
			if history[i].ToolCalls[j].Function.Name == "handoff_to_executor" {
				keep[history[i].ToolCalls[j].ID] = true
				foundHandoff = true
				break
			}
		}
		if foundHandoff {
			break
		}
	}
	keepUserImg := map[int]bool{}
	keptUserImgs := 0
	for i := len(history) - 1; i >= 0 && keptUserImgs < 2; i-- {
		if history[i].Role == "user" && len(history[i].Images) > 0 {
			keepUserImg[i] = true
			keptUserImgs++
		}
	}
	names := map[string]string{}
	for _, m := range history {
		for _, tc := range m.ToolCalls {
			names[tc.ID] = tc.Function.Name
		}
	}
	out := make([]chatMessage, len(history))
	for i, m := range history {
		out[i] = m
		switch m.Role {
		case "user":
			if len(m.Images) > 0 && !keepUserImg[i] {
				imgBytes := 0
				paths := make([]string, 0, len(m.Images))
				for _, img := range m.Images {
					imgBytes += len(img.Base64Data)
					if img.Path != "" {
						paths = append(paths, img.Path)
					}
				}
				out[i].Images = nil
				note := fmt.Sprintf("[已折叠较早的用户附带图片（%d 张：%s），如需再次查看请调用 read_image]",
					len(m.Images), strings.Join(paths, ", "))
				if strings.TrimSpace(out[i].Content) == "" {
					out[i].Content = note
				} else {
					out[i].Content += "\n" + note
				}
				stats.BytesSaved += imgBytes
			}
		case "tool":
			if keep[m.ToolCallID] {
				continue
			}
			if len(m.Images) > 0 {
				imgBytes := 0
				for _, img := range m.Images {
					imgBytes += len(img.Base64Data)
				}
				out[i].Images = nil
				out[i].Content = foldImageToolOutput(m.Content, len(m.Images))
				stats.ToolResults++
				stats.BytesSaved += imgBytes
				continue
			}
			if len(m.Content) <= maskMinPayloadBytes {
				continue
			}
			folded := foldToolOutput(m.Content, names[m.ToolCallID])
			if len(folded) >= len(m.Content) {
				continue // 折了反而更大：不折
			}
			stats.ToolResults++
			stats.BytesSaved += len(m.Content) - len(folded)
			out[i].Content = folded
		case "assistant":
			if len(m.ToolCalls) == 0 {
				continue
			}
			calls := make([]apiToolCall, len(m.ToolCalls))
			copy(calls, m.ToolCalls)
			changed := false
			for j, tc := range calls {
				if keep[tc.ID] || len(tc.Function.Arguments) <= maskMinPayloadBytes {
					continue
				}
				folded := foldToolArguments(tc.Function.Arguments)
				if len(folded) >= len(tc.Function.Arguments) {
					continue
				}
				stats.ToolArgs++
				stats.BytesSaved += len(tc.Function.Arguments) - len(folded)
				calls[j].Function.Arguments = folded
				changed = true
			}
			if changed {
				out[i].ToolCalls = calls
			}
		}
	}
	return out, stats
}

// foldToolOutput：旧工具结果的头尾预览 + 显式长度标注。
// 只读工具可以“重新调用”；写/执行/委派类不能建议重跑（run_command 不幂等）。
func foldToolOutput(content, toolName string) string {
	runes := []rune(content)
	head := clipRunes(content, maskHeadRunes)
	tail := ""
	if len(runes) > maskHeadRunes+maskTailRunes {
		tail = string(runes[len(runes)-maskTailRunes:])
	}
	hint := "需要原文请重新调用对应工具。"
	switch {
	case isReadOnlyTool(toolName):
		hint = "需要原文请重新调用该工具。"
	case toolName == "web_fetch":
		hint = "需要原文请重新调用 web_fetch。"
	case toolName != "":
		hint = "不要为了恢复原文重复执行该操作；需要时重新读取/重新生成。"
	}
	return fmt.Sprintf("[历史工具输出已折叠：原长 %d 字节，工具 %s。%s]\n%s\n…\n%s",
		len(content), toolName, hint, head, tail)
}

func foldImageToolOutput(content string, imgCount int) string {
	return fmt.Sprintf("%s\n[历史图片载荷已折叠：共 %d 张图已从本轮请求移除；需要查看请重新调用 read_image。]",
		content, imgCount)
}

// foldToolArguments：把参数 JSON 里的大字段折成短预览，保留 path/command
// 这类元信息，且输出仍是合法 JSON（部分端点会对历史参数做 JSON 校验）。
func foldToolArguments(raw string) string {
	var m map[string]any
	if err := json.Unmarshal([]byte(raw), &m); err != nil {
		return fmt.Sprintf(`{"_folded":"[历史参数已折叠：原长 %d 字节]"}`, len(raw))
	}
	for k, v := range m {
		switch val := v.(type) {
		case string:
			if len(val) > 512 {
				m[k] = clipRunes(val, 200) + fmt.Sprintf("…[已折叠 %d 字节]", len(val))
			}
		default:
			b, err := json.Marshal(v)
			if err != nil || len(b) <= 512 {
				continue
			}
			m[k] = fmt.Sprintf("[已折叠 %d 字节]", len(b))
		}
	}
	if b, err := json.Marshal(m); err == nil {
		return string(b)
	}
	return fmt.Sprintf(`{"_folded":"[历史参数已折叠：原长 %d 字节]"}`, len(raw))
}

// emitNotice：system 块。压缩/折叠/失败都必须可见（本仓“反对静默改写”）。
func (s *session) emitNotice(text string, ok bool) {
	nid := s.nextBlockID()
	s.emit(map[string]any{"t": "block_start", "id": nid, "kind": "system", "text": text})
	s.emit(map[string]any{"t": "block_end", "id": nid, "ok": ok})
}

func (s *session) emitMaskNoticeIfNeeded(stats maskStats) {
	if stats.ToolResults == 0 && stats.ToolArgs == 0 {
		return
	}
	if s.maskNoticedTurn == s.turn {
		return
	}
	s.maskNoticedTurn = s.turn
	s.emitNotice(fmt.Sprintf(
		"[已折叠较早的工具输出以控制上下文：%d 条结果、%d 处调用参数（原文仍在转录中，可重新读取）]",
		stats.ToolResults, stats.ToolArgs), true)
	s.log("context pruning: folded %d results / %d args, saved %d bytes",
		stats.ToolResults, stats.ToolArgs, stats.BytesSaved)
}

// maybeEnableMasking：Stage 1 的启用判据。
// 有 ctxCapacity：按原文估算 70% 触发（粘性，避免“折一次→读数变小→不折了”振荡）；
// 无 ctxCapacity：按绝对载荷 256KB 触发（§7.3 的裁决，不是猜分母）。
func (s *session) maybeEnableMasking(extraTokens int) {
	if s.maskOn {
		return
	}
	if s.ctxCapacity > 0 {
		raw := s.estimateRequest(s.buildRequestMessages()) + extraTokens
		if raw >= int(float64(s.ctxCapacity)*maskTriggerRatio) {
			s.maskOn = true
			s.maskKeep = maskKeepRecentTools
			s.invalidateUsageBase()
			s.log("context pruning enabled: raw estimate=%d tokens (ctx=%d)", raw, s.ctxCapacity)
		}
		return
	}
	if n := historyToolPayloadBytes(s.history); n > maskAbsoluteBytes {
		s.maskOn = true
		s.maskKeep = maskKeepRecentTools
		s.invalidateUsageBase()
		s.log("context pruning enabled by absolute payload cap (%d bytes)", n)
	}
}

// ensureContextBudget：每次发请求前的唯一水位入口（轮首 / 每次 Stream）。
// extraTokens = 尚未进入 history 的新内容（轮首的新 user 消息）。
// 返回最终应发送的 messages；ok=false 表示硬顶仍破，已发 error。
func (s *session) ensureContextBudget(extraTokens int) ([]chatMessage, bool) {
	s.maybeEnableMasking(extraTokens)

	msgs, stats := s.renderRequest()
	s.emitMaskNoticeIfNeeded(stats)
	base := s.estimateRequest(msgs)

	if s.ctxCapacity <= 0 {
		// 无分母：不做比例压缩 / LLM 摘要；只保留绝对载荷折叠（§7.3）。
		return msgs, true
	}

	trigger := s.compressTrigger()
	hard := s.hardCap()
	attempted := false

	if base >= trigger && s.compressAllowed() {
		attempted = true
		if s.compressContext(base) {
			msgs, stats = s.renderRequest()
			s.emitMaskNoticeIfNeeded(stats)
			base = s.estimateRequest(msgs)
		}
	}
	// 硬顶：即便冷却/未到软线也必须再试一次（只试一次，失败就进兜底）。
	if base+extraTokens > hard && !attempted {
		attempted = true
		if s.compressContext(base) {
			msgs, stats = s.renderRequest()
			s.emitMaskNoticeIfNeeded(stats)
			base = s.estimateRequest(msgs)
		}
	}
	// 硬顶压力下把折叠档位降到 1（只保留最后 1 条 tool 结果），再试。
	if base+extraTokens > hard && s.maskKeep > 1 {
		s.maskKeep = 1
		s.maskNoticedTurn = 0 // 更激进的折叠不是静默的：强制再发一条可见提示
		s.invalidateUsageBase()
		s.log("context hard cap: lowering mask keep to 1")
		msgs, stats = s.renderRequest()
		s.emitMaskNoticeIfNeeded(stats)
		base = s.estimateRequest(msgs)
	}
	// 最后兜底：确定性紧急压缩（只在合法 user 边界上切）。
	if base+extraTokens > hard {
		if s.emergencyCompact(base) {
			msgs, stats = s.renderRequest()
			s.emitMaskNoticeIfNeeded(stats)
			base = s.estimateRequest(msgs)
		}
	}
	if base+extraTokens > hard {
		s.log("context hard cap exceeded: estimate=%d extra=%d hard=%d ctx=%d",
			base, extraTokens, hard, s.ctxCapacity)
		s.emit(map[string]any{"t": "error", "fatal": false,
			"message": "上下文已达硬上限且压缩无法腾出足够空间，请新开会话"})
		return nil, false
	}
	return msgs, true
}

func (s *session) pct(tokens int) int {
	if s.ctxCapacity <= 0 {
		return 0
	}
	return int(float64(tokens) * 100 / float64(s.ctxCapacity))
}

// contextMessages：把当前请求视图转成 contextlog 消息（供切分/摘要）。
func (s *session) contextMessages() []contextlog.Message {
	hist := s.history
	if s.maskOn && s.maskKeep > 0 {
		hist, _ = maskHistory(s.history, s.maskKeep)
	}
	cmsgs := make([]contextlog.Message, 0, len(hist))
	for _, m := range hist {
		var tcs []contextlog.ToolCall
		for _, tc := range m.ToolCalls {
			tcs = append(tcs, contextlog.ToolCall{
				ID: tc.ID, Type: tc.Type, Index: tc.Index,
				Function: contextlog.FuncSpec{Name: tc.Function.Name, Arguments: tc.Function.Arguments},
			})
		}
		cmsgs = append(cmsgs, contextlog.Message{
			Role: m.Role, Content: m.Content, ToolCalls: tcs, ToolCallID: m.ToolCallID,
		})
	}
	return cmsgs
}

func (s *session) summaryInputLimit() int {
	limit := int(float64(s.ctxCapacity) * summaryInputRatio)
	// 摘要请求自己也要给 max_tokens 留位置：不能占满 hardCap。
	if hard := s.hardCap(); hard > 0 {
		if h := int(float64(hard) * 0.90); h < limit {
			limit = h
		}
	}
	if limit < 1 {
		limit = 1
	}
	return limit
}

// buildSummaryPrompt：逐条预览 + 总长封顶。
// ★ 与旧实现的关键差别：assistant 的 tool_calls 参数也进摘要（旧实现只拼
//
//	Content，`write_file` 改过哪个文件、`run_command` 跑了什么都丢失）。
func (s *session) buildSummaryPrompt(cmsgs []contextlog.Message, cutTo int) string {
	const header = "请对以下对话历史做精炼摘要。必须保留：用户目标、已做出的决定、已改动的文件、未完成事项、关键约束。直接输出摘要正文，不要寒暄，不超过 500 字：\n\n"
	lines := make([]string, 0, cutTo+1)
	for i := 0; i <= cutTo; i++ {
		lines = append(lines, summaryLine(cmsgs[i]))
	}
	limit := s.summaryInputLimit()
	body := strings.Join(lines, "")
	dropped := 0
	for len(lines) > 1 && contextlog.EstimateStringTokens(header+body) > limit {
		// 保留第一条（通常是用户目标），从第二条开始丢最旧的。
		lines = append(lines[:1], lines[2:]...)
		dropped++
		body = fmt.Sprintf("[已省略较早的 %d 条消息]\n", dropped) + strings.Join(lines, "")
	}
	if contextlog.EstimateStringTokens(header+body) > limit {
		body = clipRunes(body, limit*2) // 最后手段：2 字符/token
	}
	return header + body
}

func summaryLine(m contextlog.Message) string {
	switch m.Role {
	case "tool":
		return fmt.Sprintf("[tool]: %s\n", clipRunes(m.Content, 200))
	case "assistant":
		var b strings.Builder
		b.WriteString(fmt.Sprintf("[assistant]: %s\n", clipRunes(m.Content, 300)))
		for _, tc := range m.ToolCalls {
			b.WriteString(fmt.Sprintf("  (调用 %s：%s)\n",
				tc.Function.Name, clipRunes(tc.Function.Arguments, 200)))
		}
		return b.String()
	default:
		return fmt.Sprintf("[%s]: %s\n", m.Role, clipRunes(m.Content, 500))
	}
}

// compressContext：Stage 2（LLM 摘要）。返回是否真的压缩了。
func (s *session) compressContext(before int) bool {
	if s.ctxCapacity <= 0 {
		return false
	}
	if s.failSummarize {
		s.log("compression failed due to --fail-summarize")
		s.emitNotice("[上下文压缩失败: 摘要生成失败，本轮照常发送]", false)
		return false
	}
	cmsgs := s.contextMessages()
	budget := int(float64(s.ctxCapacity) * contextlog.RetainRatio)
	if budget < 1 {
		budget = 1
	}
	cutTo, ok := contextlog.FindCompressionCutPoint(cmsgs, budget)
	if !ok || cutTo < 0 {
		s.log("compression skipped: no legal cut point")
		return false
	}
	summary, err := s.generateSummary(s.buildSummaryPrompt(cmsgs, cutTo))
	if err != nil {
		s.log("summary generation failed: %v", err)
		s.emitNotice("[上下文压缩失败: 摘要生成超时或报错，本轮照常发送]", false)
		return false
	}
	summary = clipRunes(strings.TrimSpace(summary), summaryMaxRunes)
	count := cutTo + 1

	// 先做“干跑”：换完历史后重算。若没变小（例如只剩一条旧摘要可换，
	// 或保留段本来就很小），就不要写 compact、不要发 notice——那只是
	// 把摘要越摘要越薄。★ 绝不再假写 50%。
	old := s.history
	s.history = append([]chatMessage{
		{Role: "user", Content: contextlog.SummaryPrefix + summary},
	}, old[cutTo+1:]...)
	s.invalidateUsageBase()
	after := s.estimateRequest(s.buildRequestMessages())
	if after >= before {
		s.history = old
		s.log("compression discarded: no size reduction (%d -> %d)", before, after)
		return false
	}
	if s.ctxWriter != nil {
		_ = s.ctxWriter.AppendCompact(summary, 0, cutTo)
	}
	s.lastCompressTurn = s.turn

	notice := fmt.Sprintf("[上下文已压缩:%d 条 → 摘要,占用约 %d%% → 约 %d%%]",
		count, s.pct(before), s.pct(after))
	s.emitNotice(notice, true)
	s.log("compressed %d messages: %s", count, notice)
	return true
}

// deterministicSummary：Stage 3 的纯本地摘要（无 LLM、无网络）。
func deterministicSummary(msgs []contextlog.Message, cutTo int) string {
	var sb strings.Builder
	sb.WriteString("[自动紧急摘要] 以下为压缩前对话的确定性提取，可能丢失细节：\n")
	for i := 0; i <= cutTo; i++ {
		m := msgs[i]
		switch m.Role {
		case "user":
			if t := strings.TrimSpace(m.Content); t != "" {
				sb.WriteString("- 用户: " + clipRunes(t, 200) + "\n")
			}
		case "assistant":
			if t := strings.TrimSpace(m.Content); t != "" {
				sb.WriteString("- 助手: " + clipRunes(firstLine(t), 150) + "\n")
			}
			for _, tc := range m.ToolCalls {
				sb.WriteString(fmt.Sprintf("  - 调用 %s %s\n",
					tc.Function.Name, clipRunes(tc.Function.Arguments, 120)))
			}
		}
		if sb.Len() > 8000 {
			break
		}
	}
	return sb.String()
}

// emergencyCompact：硬顶将破且 LLM 摘要不可用时的最后兜底。
// ★ 只能在合法 user 边界上切；单轮内部无法安全压缩（会拆散 tool_call/tool 配对）。
func (s *session) emergencyCompact(before int) bool {
	if s.ctxCapacity <= 0 {
		return false
	}
	cmsgs := s.contextMessages()
	cutTo, ok := contextlog.FindCompressionCutPoint(cmsgs, 0)
	if !ok || cutTo < 0 {
		return false
	}
	summary := clipRunes(deterministicSummary(cmsgs, cutTo), summaryMaxRunes)
	if strings.TrimSpace(summary) == "" {
		return false
	}
	old := s.history
	s.history = append([]chatMessage{
		{Role: "user", Content: contextlog.SummaryPrefix + summary},
	}, old[cutTo+1:]...)
	s.invalidateUsageBase()
	after := s.estimateRequest(s.buildRequestMessages())
	// 最后兜底也要“至少腾出 10%”才值得写：否则只是在反复摘摘要。
	if after >= before || float64(after) > float64(before)*0.90 {
		s.history = old
		s.log("emergency compaction discarded: no meaningful reduction (%d -> %d)", before, after)
		return false
	}
	if s.ctxWriter != nil {
		_ = s.ctxWriter.AppendCompact(summary, 0, cutTo)
	}
	s.lastCompressTurn = s.turn
	s.emitNotice(fmt.Sprintf(
		"[上下文已达硬上限，已用确定性规则紧急压缩：%d 条 → 摘要（可能丢失细节），建议新开会话]",
		cutTo+1), true)
	s.log("emergency compaction: %d messages, %d%% -> %d%%",
		cutTo+1, s.pct(before), s.pct(after))
	return true
}

func (s *session) generateSummary(prompt string) (string, error) {
	reqMsgs := []chatMessage{
		{Role: "user", Content: prompt},
	}
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()

	var out strings.Builder
	cb := func(content, reasoning string) {
		out.WriteString(content)
	}
	onRetry := func(ev llmRetryEvent) {
		out.Reset()
		s.log("summary LLM retry %d/%d in %s (partial=%v): %v",
			ev.Attempt, ev.MaxRetries, ev.Delay, ev.HadPartialOut, ev.Err)
	}
	_, err := s.llm.Stream(ctx, reqMsgs, nil, cb, onRetry)
	if err != nil {
		return "", err
	}
	res := strings.TrimSpace(out.String())
	if res == "" {
		return "历史对话已汇总，此前确认的目标、改动与约束已保留。", nil
	}
	return res, nil
}

// ── LLM 流的块映射 ──────────────────────────────────────────────

// streamBlocks：把 LLM 的 content/reasoning 增量映射成协议块。
// reasoning 块在**第一个正文增量**到达时收尾（正文跟在思维链后面）；
// 全部块在流结束时收尾。cancel/错误路径 closeAll(false)。
//
// ★ v5：agentID/parentID 非空时，每个 block_start 都带上归属（§3.3），
//
//	且 delta 走**合批器**（见 agent.go deltaCoalescer）。根代理两者皆空 ⇒
//	输出与 v4 逐字节相同（delta 粒度是既有探针的读数基线，不动它）。
type streamBlocks struct {
	sess     *session
	agentID  string
	parentID string

	reasoningID   string
	textID        string
	reasoningCoal *deltaCoalescer // 仅子代理非 nil
	textCoal      *deltaCoalescer
	assistantText strings.Builder
}

func (b *streamBlocks) onDelta(content, reasoning string, ctx context.Context) {
	if ctx.Err() != nil {
		return
	}
	if reasoning != "" {
		if b.reasoningID == "" {
			b.reasoningID = b.sess.nextBlockID()
			b.sess.emitBlock(map[string]any{"t": "block_start", "id": b.reasoningID, "kind": "reasoning"},
				b.agentID, b.parentID)
			b.reasoningCoal = b.newCoalescer(b.reasoningID)
		}
		b.writeDelta(b.reasoningID, b.reasoningCoal, reasoning)
	}
	if content != "" {
		if b.reasoningID != "" && b.textID == "" {
			// 正文开始 ⇒ 思维链结束（同一次增量也可能两者都有）。
			// ★ 必须清 reasoningID：closeAll 只管「仍打开的块」——
			//   不清会二次发 end，正是 I1 抓出来的那类缺陷。
			b.closeReasoning(true)
		}
		if b.textID == "" {
			b.textID = b.sess.nextBlockID()
			b.sess.emitBlock(map[string]any{"t": "block_start", "id": b.textID, "kind": "assistant"},
				b.agentID, b.parentID)
			b.textCoal = b.newCoalescer(b.textID)
		}
		b.writeDelta(b.textID, b.textCoal, content)
		b.assistantText.WriteString(content)
	}
}

func (b *streamBlocks) newCoalescer(id string) *deltaCoalescer {
	if b.agentID == "" {
		return nil // 根代理：直发，保持 v4 的 delta 粒度
	}
	return newDeltaCoalescer(b.sess, id)
}

func (b *streamBlocks) writeDelta(id string, coal *deltaCoalescer, text string) {
	if coal != nil {
		coal.add(text)
		return
	}
	b.sess.emit(map[string]any{"t": "delta", "id": id, "text": text})
}

func (b *streamBlocks) closeReasoning(ok bool) {
	if b.reasoningID == "" {
		return
	}
	if b.reasoningCoal != nil {
		b.reasoningCoal.close() // 先把积压的 delta 冲出去，再发 end
		b.reasoningCoal = nil
	}
	b.sess.emit(map[string]any{"t": "block_end", "id": b.reasoningID, "ok": ok})
	b.reasoningID = ""
}

func (b *streamBlocks) closeText(ok bool) {
	if b.textID == "" {
		return
	}
	if b.textCoal != nil {
		b.textCoal.close()
		b.textCoal = nil
	}
	b.sess.emit(map[string]any{"t": "block_end", "id": b.textID, "ok": ok})
	b.textID = ""
}

func (b *streamBlocks) closeAll(ok bool) {
	b.closeReasoning(ok)
	b.closeText(ok)
}

// resetForRetry：流中途断开准备重发时，先以 ok:false 收尾尚未关闭的残块（守 I1），
// 再清空已累积的 assistantText，确保重发分配新块 id 且不把残缺正文拼进历史。
func (b *streamBlocks) resetForRetry() {
	b.closeAll(false)
	b.assistantText.Reset()
}

// ── 请求消息组装 ────────────────────────────────────────────────

// renderRequest：系统消息（现建——工作区切换即时生效）+ **折叠后的历史视图**。
// ★ 返回的 stats 供 ensureContextBudget 发可见提示；它是纯函数，不改 s.history。
func (s *session) renderRequest() ([]chatMessage, maskStats) {
	permHint := "write_file / edit_file / run_command / web_fetch 每次都要经过用户确认"
	switch s.permissionMode {
	case permissionPlan:
		permHint = "当前处于只读规划模式（plan）：只可使用 read_file / read_image / list_dir / find_files / grep / task / todo_write / ask_user / web_fetch（需确认）调研、澄清需求与制定方案；方案制定完成后调用 propose_plan 提交实施计划，待用户一键批准退出规划模式后再开始实施；已禁止 write_file / edit_file / run_command 与外部 MCP 工具"
	case permissionEdit:
		permHint = "当前处于写入自动模式（edit）：工作区内（.git/ 除外）的 write_file / edit_file 自动放行；run_command、web_fetch 与外部 MCP 仍需用户确认"
	case permissionAuto:
		permHint = "当前处于全自动模式（auto，L1 沙盒开启）：工作区内（.git/ 除外）的写工具与常规非破坏性 run_command 自动放行；删除/破坏性命令、web_fetch 与外部 MCP 仍需用户确认"
	}
	if s.inOrchestratorPlan() {
		permHint = "当前处于双模型编排的只读规划阶段（Planner）：仅可使用 read_file / read_image / list_dir / find_files / grep / task / todo_write / ask_user / web_fetch（需确认）调研、澄清需求与制定方案；禁止直接调用 write_file / edit_file / run_command 与外部 MCP 工具，改动工作区或执行命令必须通过 handoff_to_executor 交接给实施模型（Executor）"
	}
	editRule := "改动代码优先 edit_file（逐字节精确替换），只有新建或整体重写才用 write_file；" +
		"一条命令只做一件事，别把多步 shell 塞进一次调用。\n"
	if s.inOrchestratorPlan() {
		editRule = "你当前处于只读规划阶段，不直接编辑文件或运行命令；具体改动步骤与验证命令请在 handoff_to_executor 的计划中明确给出。\n"
	}
	sys := fmt.Sprintf("你是一个运行在用户本机 GUI（harness）里的编码 agent。当前工作区：%s。\n"+
		"相对路径以工作区为根解析；越界路径（含符号链接指向外面）会被直接拒绝。\n"+
		"工具：read_file / read_image / list_dir / find_files / grep 可直接用（read_image 用于读取图片文件）；%s，"+
		"被拒绝时不要重试同一操作，先解释你要做什么或换个做法。\n"+
		editRule+
		"工作区记忆：仅限当前工作区（不跨工作区）。根目录 AGENTS.md 为只读项目契约；.ecdi/memory/MEMORY.md 为常驻索引（预算为上下文容量的 10%%）；.ecdi/memory/topics/*.md 为按需专题，请用 memory_search / memory_read 检索读取，用 memory_save / memory_delete 维护（严禁写入密钥、一次性 todo 进度或可直接从代码读到的易失细节，严禁修改 AGENTS.md）。"+
		"todo_write 是可选的待办清单工具：处理复杂多步任务时可按需调用它向用户同步进度（整表覆盖，同一时刻最多一项 in_progress）；"+
		"简单任务或无需跟踪时不必调用。"+
		"ask_user 用于在需求存在真实歧义或有多个合理方案时向用户弹出结构化选项卡片（2–6 项，支持单选/多选/自定义）澄清，明确需求不要滥用。"+
		"web_fetch 用于抓取公网 HTTP/HTTPS 网页或文本接口正文（每次需用户确认）。"+
		"用用户的语言回答。", s.cwd, permHint)
	if s.agents.on {
		sys += fmt.Sprintf("\n你还可以用 task 工具把**只读**探查任务派给子代理"+
			"（同一条回复里给多个 task 会并行，最多 %d 路；每个子代理上限 %d 轮 / %s）。"+
			"子代理看不到我们的对话，任务描述必须自足；它只回一段结论，过程不进你的上下文。"+
			"适合互不依赖的调查（找入口、查定义、比对两处实现）；写文件/跑命令不要派——子代理只能读。",
			s.agents.maxParallel, s.agents.maxTurns, s.agents.timeout)
	}
	if s.memResult != nil && s.memResult.PromptText != "" {
		sys += s.memResult.PromptText
	}
	if len(s.rollbackNotes) > 0 {
		sys += "\n[用户已撤销的文件变更] " + strings.Join(s.rollbackNotes, "；")
	}
	if s.inOrchestratorPlan() {
		sys += "\n[双模型编排 · 规划阶段（Planner）] 你是规划模型（Planner，只读权限），不是实施模型（Executor）。" +
			"你只负责只读调研与方案设计：纯问答或无需改动的请求请直接回答用户；" +
			"任何需要改动工作区或执行命令的请求（包括用户要求“继续/接着做/修复/补充测试”），" +
			"都必须先用只读工具摸清现状，再调用 handoff_to_executor 提交完整实施计划并交接给实施模型执行。" +
			"历史中带 [实施模型 Executor ...] 标记的消息是上一阶段实施模型的执行记录，不代表你当前拥有实施权限；" +
			"若收到实施模型的 request_replan 退回，请复核阻塞后修订计划并重新交接，或向用户说明无法继续的原因。" +
			"规划阶段若沉淀出长期有效的架构决策或工作区约束，可调用 memory_save 写入工作区记忆。"
	} else if s.inOrchestratorExecute() {
		sys += "\n[双模型编排 · 实施阶段（Executor）] 你是实施模型（Executor），负责严格按规划模型交接的计划实施与验证。" +
			"执行纪律：1）收到计划后直接连续调用工具推进，不要在每步之间停下来口头预告“接下来我将…”或询问用户是否继续；" +
			"2）多步骤任务建议用 todo_write 跟踪并在每步完成后更新状态，确保全部完成；" +
			"3）若发现前置假设不成立、连续两次验证失败或需要调整整体方案，请调用 request_replan 退回规划模型复核；" +
			"4）只有在全部计划步骤与验证都已完成时，才停止调用工具并向用户汇报最终结果。"
	}
	if s.transientRetryHint != "" {
		sys += "\n[系统续行指令] " + s.transientRetryHint
	}
	hist := s.history
	var stats maskStats
	if s.maskOn && s.maskKeep > 0 {
		hist, stats = maskHistory(s.history, s.maskKeep)
	}
	hist = sanitizeHistoryForModel(hist, s.activeModelTag())
	if s.orch != nil && s.orch.enabled {
		hist = prepareOrchestratorHistory(hist, s.orch.phase, s.orch.plannerCfg.Model, s.orch.executorCfg.Model)
	}
	msgs := make([]chatMessage, 0, len(hist)+1)
	msgs = append(msgs, chatMessage{Role: "system", Content: sys})
	return append(msgs, hist...), stats
}

// buildRequestMessages：系统消息 + 历史视图（折叠只影响这里，不改历史本身）。
func (s *session) buildRequestMessages() []chatMessage {
	msgs, _ := s.renderRequest()
	return msgs
}

// parseArgs：arguments 字符串 → map（GUI 的 args 卡片直接显示）。
// 解析失败回退为 {"_raw": 原文}——参数串是模型生成的，不保证合法 JSON。
func parseArgs(raw string) map[string]any {
	var m map[string]any
	if raw != "" && json.Unmarshal([]byte(raw), &m) == nil {
		return m
	}
	if raw == "" {
		return map[string]any{}
	}
	return map[string]any{"_raw": raw}
}

// badToolArguments：工具参数必须是合法的 JSON object（空串 = 无参调用的合法写法）。
// 返回 true 时 raw 是（按 rune 截到 500 的）原始参数，供工具观察回给模型。
func badToolArguments(raw string) (string, bool) {
	trimmed := strings.TrimSpace(raw)
	if trimmed == "" {
		return "", false
	}
	var obj map[string]any
	if err := json.Unmarshal([]byte(trimmed), &obj); err == nil && obj != nil {
		return "", false
	}
	runes := []rune(raw)
	if len(runes) > 500 {
		return string(runes[:500]) + "…", true
	}
	return raw, true
}

// summarizeArgs：ask 问题里的参数摘要（≤200 字符——问题要一眼能读完）。
// ★ 按 rune 截断：省略号「…」占 3 字节，按字节切会把摘要切在多字节字符中间。
func summarizeArgs(raw string) string {
	raw = strings.TrimSpace(raw)
	if raw == "" {
		raw = "（无参数）"
	}
	runes := []rune(raw)
	if len(runes) > 200 {
		raw = string(runes[:200]) + "…"
	}
	return raw
}

// ── P3.6（协议 v4）：model 热切换 ────────────────────────────────

// sanitizeProviderID：提供商 id → 环境变量片段（非字母数字 → '_'，大写）。
// GUI 注入 ECDI_PROVIDER_<SAN>_URL / _KEY / _ID；core 按同一函数对齐——
// 两端各写一份是必须的（环境变量名不能带 '.'），但**映射规则只有这一条**。
func sanitizeProviderID(id string) string {
	out := make([]rune, 0, len(id))
	for _, r := range strings.ToUpper(id) {
		if (r >= 'A' && r <= 'Z') || (r >= '0' && r <= '9') {
			out = append(out, r)
		} else {
			out = append(out, '_')
		}
	}
	return string(out)
}

// handleModelSwitch：`model` 请求（协议 §4 / I11）。
// 仅 idle 受理（GUI 在 running/waiting 时排队，idle 后才发——「等上一个完整
// 输出完」在 GUI 侧兑现；非 idle 到达 = 回 ok:false，与交错拒绝同规则）。
// 切换不改 state、不丢 history——agent loop 的 messages 原样带给新模型。
// handleModeSwitch：权限模式切换（协议 v7 §3.15 / I15）。
//
// 形状抄 handleModelSwitch：无论成败都回一条 `mode` 确认——成功回报「已采用」的档，
// 失败回报「当前仍在生效」的档。GUI 用它对齐本地状态，**不必猜**（猜错的方向
// 要么让界面少一层确认，要么让用户以为还在确认）。
// ★ 只在 idle 受理：切换发生在两轮之间；正在进行的那一轮已经过了门，不追溯。
func (s *session) handleModeSwitch(msg wire.GuiMsg, arrived wire.State) {
	s.log("mode switch request: id=%q mode=%q (arrived=%s)", msg.ID, msg.Mode, arrived)
	ack := map[string]any{"t": "mode", "id": msg.ID, "ok": false, "mode": s.permissionMode}
	switch {
	case msg.ID == "":
		ack["message"] = "mode 缺少 id（I15）"
	case arrived != wire.StateIdle:
		ack["message"] = fmt.Sprintf("请求到达时状态是 %s，权限模式切换只在 idle 受理", arrived)
	case !validPermissionMode(msg.Mode):
		ack["message"] = fmt.Sprintf("未知权限模式 %q（只认 plan / ask / edit / auto）", msg.Mode)
	default:
		if msg.Mode == permissionAuto {
			if ok, why := autoSandboxReady(); !ok {
				ack["message"] = why
				break
			}
		}
		s.permissionMode = msg.Mode
		s.toolDefsEstOK = false
		s.invalidateUsageBase()
		ack["ok"] = true
		ack["mode"] = msg.Mode
		s.log("permission mode adopted: %s", msg.Mode)
	}
	s.emit(ack)
}

func (s *session) handleModelSwitch(msg wire.GuiMsg, arrived wire.State) {
	// ★ 两个容量参数是**指针**（省略 ≠ 0）：日志里要能看出"没带"与"带了 0"的区别，
	//   否则排查"切过去分母还是上一个模型的"时，日志会显示 context=0 而看不出根因。
	ctxDesc := "absent"
	if msg.Context != nil {
		ctxDesc = strconv.FormatInt(*msg.Context, 10)
	}
	outDesc := "absent"
	if msg.MaxOutput != nil {
		outDesc = strconv.FormatInt(*msg.MaxOutput, 10)
	}
	s.log("model switch request: id=%q provider=%q model=%q role=%q context=%s maxOutput=%s (arrived=%s)",
		msg.ID, msg.Provider, msg.Model, msg.Role, ctxDesc, outDesc, arrived)

	ack := map[string]any{"t": "model", "id": msg.ID, "ok": false,
		"provider": msg.Provider}
	if msg.ID == "" {
		ack["message"] = "model 缺少 id（I11）"
		s.emit(ack)
		return
	}
	if arrived != wire.StateIdle {
		ack["message"] = fmt.Sprintf("请求到达时状态是 %s，模型切换只在 idle 受理", arrived)
		s.emit(ack)
		return
	}
	// ★★ 2026-12（协议 §3.11「`role`」）：model 请求按**编排角色**分流。
	//   空 = 老 GUI ⇒ planner（旧行为逐位不变）；"executor" 要求编排器已启用，
	//   否则如实拒绝——静默降级成 planner 会让用户以为调了实施模型而实际改了
	//   规划模型（骗人的界面，正是本仓库最想抓的那类失败）。
	role := strings.ToLower(strings.TrimSpace(msg.Role))
	switch role {
	case "":
		role = rolePlanner
	case rolePlanner:
	case roleExecutor:
		if s.orch == nil || !s.orch.enabled {
			ack["message"] = "未启用双模型编排器，role:\"executor\" 无处可落（未改动任何配置）"
			s.emit(ack)
			return
		}
	default:
		ack["message"] = fmt.Sprintf("未知 role %q（只认 planner / executor）", msg.Role)
		s.emit(ack)
		return
	}
	san := sanitizeProviderID(msg.Provider)
	pc, ok := s.providers[msg.Provider]
	if !ok {
		for id, cand := range s.providers {
			if sanitizeProviderID(id) == san {
				pc, ok = cand, true
				break
			}
		}
	}
	if !ok {
		ack["message"] = "未知提供商（启动时未注入该提供商的凭据）"
		s.emit(ack)
		return
	}
	// ★ 2026-10-27：请求可指定**同一提供商下的另一个模型**（§4 可选 `model`）。
	//   空 = 沿用注册表里已登记的模型名。注册表条目也可能是空的（GUI 没注入
	//   `_MODEL`、老 GUI 也不发这个字段）——那种情况必须**如实拒绝**：放行会
	//   构造出请求体 `"model": ""`，端点回 400 时用户只能看到一句无关的 API
	//   错误，根因（模型名没传过来）被埋掉。
	if msg.Model != "" {
		pc.Model = msg.Model
	}
	if pc.Model == "" {
		ack["message"] = "该提供商没有可用模型名（请求未带 model，启动时也未注入 ECDI_PROVIDER_*_MODEL）"
		s.emit(ack)
		return
	}
	// ★★ 2026-12：executor 分支在此**分道**——只覆盖实施模型的配置与流，
	//   planner 侧（s.llm / s.activeCfg / phase）一概不动，除非此刻正处于
	//   execute 阶段（那时激活模型本来就是 executor，必须跟着对齐容量与折叠，
	//   否则百分比分母与实际 tokenizer 都是上一个配置的）。
	if role == roleExecutor {
		s.handleExecutorModelSwitch(msg, pc, ack)
		return
	}
	nextCtx := s.ctxCapacity
	if msg.Context != nil {
		nextCtx = int(*msg.Context)
	}
	nextOut := s.maxOutput
	if msg.MaxOutput != nil {
		nextOut = int(*msg.MaxOutput)
	}
	if msg.ThinkingStyle != nil {
		pc.ThinkingStyle = *msg.ThinkingStyle
	}
	if msg.ThinkingEffort != nil {
		pc.ThinkingEffort = *msg.ThinkingEffort
	}
	pc.Context = nextCtx
	pc.MaxOutput = nextOut
	stream, err := newLLMStreamer(pc, s.log)
	if err != nil {
		ack["message"] = err.Error()
		s.emit(ack)
		return
	}
	s.ctxCapacity = nextCtx
	s.maxOutput = nextOut
	s.providers[msg.Provider] = pc
	s.llm = stream
	s.activeCfg = pc
	if s.orch != nil && s.orch.enabled {
		s.orch.plannerCfg = pc
		s.orch.plannerLLM = stream
		if s.orch.phase != orchPhasePlan {
			s.orch.phase = orchPhasePlan
		}
	}

	// 换模型 = 换 tokenizer + 换分母：折叠档位重新按新窗口评估，
	// 估算锚点立即失效（折叠可逆是选 B 的核心理由：切到大窗口能再用回原文）。
	s.maskOn = false
	s.maskKeep = maskKeepRecentTools
	s.maskNoticedTurn = 0
	s.invalidateUsageBase()

	// ack 的 `role` 只有 executor 请求才会出现（planner 的 ack 形状与旧版逐位一致，
	// 老 GUI 的解析路径不需要多认识一个字段）。
	ack["ok"] = true
	ack["model"] = pc.Model
	ack["context"] = s.ctxCapacity
	effOut := effectiveMaxOutput(pc)
	ack["maxOutput"] = effOut
	effStyle, effEffort := effectiveThinkingAck(pc.APIFormat, pc.ThinkingStyle, pc.ThinkingEffort)
	if (pc.APIFormat == "" || pc.APIFormat == llmAPIFormatOpenAIChat) &&
		strings.TrimSpace(pc.ThinkingStyle) != "" && effStyle == "" {
		s.log("model switch: unknown thinkingStyle %q ignored", pc.ThinkingStyle)
	}
	if effStyle != "" {
		ack["thinkingStyle"] = effStyle
	}
	if effEffort != "" {
		ack["thinkingEffort"] = effEffort
	}
	s.emit(ack)
	s.log("model switched: provider=%q apiFormat=%s model=%q context=%d maxOutput=%d thinking=%s/%s (history kept)",
		msg.Provider, pc.APIFormat, pc.Model, s.ctxCapacity, effOut, effStyle, effEffort)
}

// handleExecutorModelSwitch：`model` 请求带 `role:"executor"` 的分支（协议 §3.11）。
//
// ★ 为什么要单独一条路径（2026-12）：编排器下思考强度必须能**单独**改到实施模型。
//   在此之前 `model` 请求只有一个隐含目标（主配置 = 规划模型），于是「实施阶段点
//   思考 chip」会**既调不到执行模型、又把规划模型配置污染掉**——阶段的 chip 显示
//   执行模型（§3.17 事件切换激活模型），配置却被写到 planner，两边都不是用户要的。
//
// 语义（与 planner 分支的关键差别）：
//   - 只动 s.orch.executorCfg / executorLLM 与提供商注册表条目；
//   - **不改 phase**、不改 s.orch.plannerCfg；
//   - 仅当此刻处于 execute 阶段（激活模型本来就是 executor）才把 s.llm / s.activeCfg /
//     容量 / 折叠 / 用量锚点对齐到新配置——那时不对齐，分母与 tokenizer 都会是旧配置的；
//     阶段没变 ⇒ **不发** orchestrator 事件（事件描述的是阶段切换，这里没有切换）。
func (s *session) handleExecutorModelSwitch(msg wire.GuiMsg, pc llmConfig, ack map[string]any) {
	ack["ok"] = false
	if s.orch == nil || !s.orch.enabled {
		ack["message"] = "未启用双模型编排器，role:\"executor\" 无处可落（未改动任何配置）"
		s.emit(ack)
		return
	}
	// ★ 起点选择：同一提供商 ⇒ 以现有 executorCfg 为基（保留启动期注入的 Key/BaseURL
	//   与两个容量），否则以注册表条目为基并补齐 Driver。**不能**直接拿注册表条目起步：
	//   那会把 executor 启动期不带进注册表的字段（如 env-only 配置）抹掉。
	base := s.orch.executorCfg
	if sanitizeProviderID(base.ProviderID) != sanitizeProviderID(msg.Provider) {
		base = pc
		base.ProviderID = msg.Provider
		base.Driver = s.activeCfg.Driver
	}
	if strings.TrimSpace(base.BaseURL) == "" || (base.Driver == llmDriverOpenAI && strings.TrimSpace(base.Key) == "") {
		ack["message"] = fmt.Sprintf("提供商 %q 缺少 BaseURL 或 API Key，实施模型无法切换", msg.Provider)
		s.emit(ack)
		return
	}
	// `model` 省略 ⇒ 沿用 executor 现值（与 planner 分支的「沿用注册表」同精神）。
	if msg.Model != "" {
		base.Model = msg.Model
	}
	if base.Model == "" {
		ack["message"] = "实施模型没有可用模型名（请求未带 model，且 executor 配置也没有）"
		s.emit(ack)
		return
	}
	// 三个参数都是**指针/有默认**语义：没带 = 沿用 executor 现值，带了 = 以它为准
	// （0 的语义是清零，见协议 §3.11「省略与 0」）。
	if msg.Context != nil {
		base.Context = int(*msg.Context)
	}
	if msg.MaxOutput != nil {
		base.MaxOutput = int(*msg.MaxOutput)
	}
	if msg.ThinkingStyle != nil {
		base.ThinkingStyle = *msg.ThinkingStyle
	}
	if msg.ThinkingEffort != nil {
		base.ThinkingEffort = *msg.ThinkingEffort
	}
	stream, err := newLLMStreamer(base, s.log)
	if err != nil {
		ack["message"] = err.Error()
		s.emit(ack)
		return
	}
	s.orch.executorCfg = base
	s.orch.executorLLM = stream

	inExecute := s.orch.phase == orchPhaseExecute
	if inExecute {
		s.llm = stream
		s.activeCfg = base
		s.ctxCapacity = base.Context
		s.maxOutput = base.MaxOutput
		// 与 switchOrchestratorPhase 同一组复位：换配置 = 换 tokenizer + 换分母。
		s.maskOn = false
		s.maskKeep = maskKeepRecentTools
		s.maskNoticedTurn = 0
		s.toolDefsEstOK = false
		s.invalidateUsageBase()
	}

	ack["ok"] = true
	ack["role"] = roleExecutor
	ack["model"] = base.Model
	ack["context"] = base.Context
	effOut := effectiveMaxOutput(base)
	ack["maxOutput"] = effOut
	effStyle, effEffort := effectiveThinkingAck(base.APIFormat, base.ThinkingStyle, base.ThinkingEffort)
	if (base.APIFormat == "" || base.APIFormat == llmAPIFormatOpenAIChat) &&
		strings.TrimSpace(base.ThinkingStyle) != "" && effStyle == "" {
		s.log("executor model switch: unknown thinkingStyle %q ignored", base.ThinkingStyle)
	}
	if effStyle != "" {
		ack["thinkingStyle"] = effStyle
	}
	if effEffort != "" {
		ack["thinkingEffort"] = effEffort
	}
	s.emit(ack)
	s.log("executor model switched: provider=%q apiFormat=%s model=%q context=%d maxOutput=%d thinking=%s/%s phase=%s active=%t",
		msg.Provider, base.APIFormat, base.Model, base.Context, effOut,
		effStyle, effEffort, s.orch.phase, inExecute)
}

// ── v3：工作区租约（与假 core 同构；注释从简，语义见 wire/session 原始出处）──

func (s *session) rejectPrompt(msg wire.GuiMsg, reason string) {
	s.log("REJECT prompt (client_id=%q): %s", msg.ClientID, reason)
	payload := map[string]any{"t": "error", "fatal": false, "message": reason}
	if msg.ClientID != "" {
		payload["client_id"] = msg.ClientID
	}
	s.emit(payload)
}

func sameWorkspacePath(a, b string) bool {
	ca := filepath.Clean(strings.TrimSpace(a))
	cb := filepath.Clean(strings.TrimSpace(b))
	if ca == "" || cb == "" {
		return ca == cb
	}
	if runtime.GOOS == "windows" {
		return strings.EqualFold(ca, cb)
	}
	return ca == cb
}

func formatSkippedCheckpoints(skipped []checkpointSkippedFile) string {
	if len(skipped) == 0 {
		return ""
	}
	parts := make([]string, 0, len(skipped))
	for _, sk := range skipped {
		parts = append(parts, fmt.Sprintf("%s（%s）", sk.Path, sk.Reason))
	}
	return strings.Join(parts, "、")
}

func (s *session) handleWorkspace(msg wire.GuiMsg, arrived wire.State) {
	s.log("workspace request: id=%q path=%q (arrived=%s, pending=%v)",
		msg.RequestID, msg.Path, arrived, s.pendingWs != nil)
	if msg.RequestID == "" {
		s.emit(map[string]any{"t": "error", "fatal": false,
			"message": "workspace 缺少 request_id（v3 §3.9）"})
		return
	}
	if s.pendingWs != nil {
		s.nackWorkspace(msg.RequestID, msg.Path, "已有一个未决的工作区请求（一次只允许一个）")
		return
	}
	if arrived != wire.StateIdle {
		s.nackWorkspace(msg.RequestID, msg.Path,
			fmt.Sprintf("请求到达时状态是 %s，工作区切换只在 idle 受理", arrived))
		return
	}
	resolved, err := wire.NormalizeWorkspace(msg.Path)
	if err != nil {
		s.nackWorkspace(msg.RequestID, msg.Path, err.Error())
		return
	}
	// 同步完成（真 core 的目录检查是本地操作，无未决窗口；§3.9 不发 state）
	if err := os.Chdir(resolved); err != nil {
		s.nackWorkspace(msg.RequestID, msg.Path, fmt.Sprintf("切换失败：%v", err))
		return
	}
	changed := !sameWorkspacePath(s.cwd, resolved)
	s.cwd = resolved
	s.jobs.setWorkspace(s.cwd, s.sessionID)
	if changed || s.checkpoints == nil {
		s.checkpoints = newCheckpointStore(s.cwd, s.sessionID)
	s.jobs.setWorkspace(s.cwd, s.sessionID)
		s.rollbackNotes = nil
	}
	if s.ctxWriter != nil {
		_ = s.ctxWriter.Close()
		s.ctxWriter = nil
	}
	s.log("workspace switched: %s", s.cwd)
	oldHad := s.memResult != nil && len(s.memResult.Files) > 0
	s.loadMemories()
	// 记忆区段是 system prompt 的一部分：换了工作区，估算锚点即失效。
	s.invalidateUsageBase()
	newHas := s.memResult != nil && len(s.memResult.Files) > 0
	if oldHad || newHas {
		s.emitMemories()
	}
	// ★ 2026-11-07：MCP 配置随工作区重发现（mcp.json 是项目级配置）。
	//   本入口已在 idle 门后；重发现是本地操作 + 服务启动（有超时），不发 state。
	s.rebuildMCPHubForWorkspace()
	s.emit(map[string]any{"t": "workspace", "request_id": msg.RequestID,
		"ok": true, "path": resolved})
}

func (s *session) nackWorkspace(requestID, rawPath, reason string) {
	s.log("REJECT workspace %s: %s", requestID, reason)
	s.emit(map[string]any{"t": "workspace", "request_id": requestID,
		"ok": false, "path": rawPath, "message": reason})
}

func (s *session) commitTurnCheckpoint() {
	if s.checkpoints == nil {
		return
	}
	cp, skipped, err := s.checkpoints.commitTurn()
	if err != nil {
		s.log("checkpoint commit failed (turn=%d): %v", s.turn, err)
		return
	}
	if cp == nil {
		if len(skipped) > 0 {
			s.emitNotice(fmt.Sprintf("[检查点] 第 %d 轮写入未生成检查点（回退不可覆盖）：%s",
				s.turn, formatSkippedCheckpoints(skipped)), true)
		}
		return
	}
	ev := map[string]any{
		"t":     "checkpoint",
		"phase": "created",
		"turn":  cp.Turn,
		"label": cp.Label,
		"files": cp.Diffs,
	}
	if len(cp.Skipped) > 0 {
		ev["skipped"] = cp.Skipped
	}
	s.emit(ev)
	if len(cp.Skipped) > 0 {
		s.emitNotice(fmt.Sprintf("[检查点] 第 %d 轮有 %d 个文件未纳入快照（回退将跳过）：%s",
			cp.Turn, len(cp.Skipped), formatSkippedCheckpoints(cp.Skipped)), true)
	}
}

func (s *session) handleCheckpoint(msg wire.GuiMsg, arrived wire.State) {
	s.log("checkpoint request: id=%q action=%q turn=%d (arrived=%s)",
		msg.ID, msg.Action, msg.Turn, arrived)
	ack := map[string]any{
		"t":     "checkpoint",
		"phase": "rollback",
		"id":    msg.ID,
		"ok":    false,
	}
	switch {
	case msg.ID == "":
		ack["message"] = "checkpoint 缺少 id（I16）"
	case arrived != wire.StateIdle:
		ack["message"] = fmt.Sprintf("请求到达时状态是 %s，检查点撤销只在 idle 受理", arrived)
	case s.pendingWs != nil:
		ack["message"] = "工作区请求未决，暂不可撤销检查点"
	case msg.Action != "rollback":
		ack["message"] = fmt.Sprintf("未知 checkpoint action %q（仅支持 rollback）", msg.Action)
	case msg.Turn < 1:
		ack["message"] = fmt.Sprintf("无效回合号 %d（必须 >= 1）", msg.Turn)
	default:
		res, err := s.checkpoints.rollbackToTurn(msg.Turn, msg.Force)
		if err != nil {
			if errors.Is(err, errCheckpointDrift) {
				ack["drifted"] = res.Drifted
				ack["message"] = fmt.Sprintf("检测到外部修改（%s），回退将覆盖当前磁盘内容；确认覆盖请再次点击强制撤销",
					strings.Join(res.Drifted, "、"))
				break
			}
			ack["message"] = err.Error()
			break
		}
		memoryTouched := false
		for _, p := range append(append([]string(nil), res.Restored...), res.Deleted...) {
			if s.isWorkspaceMemoryPath(p) {
				memoryTouched = true
				break
			}
		}
		if memoryTouched {
			s.loadMemories()
			s.invalidateUsageBase()
			s.emitMemories()
		}
		note := fmt.Sprintf("已回退第 %d 轮起共 %d 轮文件快照（恢复 %d 个、删除 %d 个文件）",
			msg.Turn, len(res.RevertedTurns), len(res.Restored), len(res.Deleted))
		if len(res.Skipped) > 0 {
			note += fmt.Sprintf("；跳过 %d 个未快照文件（%s）",
				len(res.Skipped), formatSkippedCheckpoints(res.Skipped))
		}
		s.rollbackNotes = append(s.rollbackNotes, note)
		if len(s.rollbackNotes) > 5 {
			s.rollbackNotes = s.rollbackNotes[len(s.rollbackNotes)-5:]
		}
		ack["ok"] = true
		ack["turn"] = msg.Turn
		ack["revertedTurns"] = res.RevertedTurns
		ack["restored"] = res.Restored
		ack["deleted"] = res.Deleted
		if len(res.Skipped) > 0 {
			ack["skipped"] = res.Skipped
		}
		s.emit(ack)
		s.emitNotice("[检查点] "+note, true)
		return
	}
	s.emit(ack)
}
