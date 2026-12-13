// ecdi-core —— ECDI_fake_harness 的「真 core」（P3：真模型 + 真工具）。
//
// 定位：protocol/PROTOCOL.md 契约的**第一个非假 core 消费者**——
// OpenAI 兼容端点（--base-url/--model/--key，不绑厂商）+ 十件真工具
// （只读四件：read_file / list_dir / find_files / grep；写入执行：write_file /
// edit_file / run_command，这三件默认逐次过 ask 门；作业控制：job_output /
// job_kill / job_list）。协议与 GUI 两侧已就绪，本程序补齐 core 侧。
//
// 用法（由 harness_gui 拉起；也可手工对管道调试）：
//
//	ecdi-core --base-url https://…/v4 --model glm-4.6 [--key sk-…]
//	          [--context 128000] [--allow-tools list_dir,grep]
//	          [--allow-readonly-commands]
//	          [--workspace D:/work/project] [--quiet]
//	ecdi-core --provider=script [--script demo|job] [--workspace D:/work/project]
//
// 密钥：--key 优先；缺省读环境变量 ECDI_CORE_KEY（推荐——不进命令行历史）。
// 两者皆空 ⇒ 启动即退出（stderr 说明，不猜、不带病运行）。
//
// ★ 安全边界（docs/positioning.md §4）：协议不是安全边界；ask 门是人在环控制；
// OS 级隔离是**运行者**的前置条件。只读四件把风险降了，没有除——
// read_file 读得到**工作区内**一切可读文件（`resolveInWorkspace` 兜住越界，
// tools.go:96），这正是它们可以默认免 ask、而写工具必须过 ask 的分别。
package main

import (
	"flag"
	"fmt"
	"os"
	"strings"
	"sync/atomic"
	"time"

	"ecdi-fake-core/internal/wire"
)

func main() {
	provider := flag.String("provider", llmDriverOpenAI, "模型来源驱动：openai（默认）/ script（无凭据确定性演示）")
	apiFormat := flag.String("api-format", "", "API 协议格式：openai-chat（默认）/ openai-responses / anthropic")
	scriptName := flag.String("script", "demo", "script 驱动剧本：demo（目录 + 写入 ask）/ job（真实后台作业）")
	baseURL := flag.String("base-url", "", "API 端点根（OpenAI 兼容 / Responses / Anthropic）；openai 驱动必填")
	model := flag.String("model", "", "模型名；openai 驱动必填，script 默认 script-demo / script-job")
	key := flag.String("key", "", "API 密钥；缺省读环境变量 ECDI_CORE_KEY")
	contextTokens := flag.Int("context", 0, "上下文窗口容量（token）；0 = 不发 hello.context（GUI 显示 —）")
	maxOutput := flag.Int("max-output", 0, "请求体 max_tokens；0 = 不发（端点默认）")
	thinkingStyle := flag.String("thinking-style", "", "思考协议风格：reasoning_effort / thinking / enable_thinking；空 = 不发")
	thinkingEffort := flag.String("thinking-effort", "", "思考开关或强度：off / on / low / medium / high / 自定义；空 = 不发")
	providerID := flag.String("provider-id", "", "初始提供商 id（model 切换按它寻址；切走再切回靠它注册）")
	// ★★ 2026-11-02：默认豁免只读四件（用户实测反馈「权限门过于严格」）。
	//   为什么可以免确认：ask 门拦的是**会改变世界**的动作；这四件都只读，且
	//   `resolveInWorkspace` 已把路径**解析后**钉在工作区内（tools.go:96——
	//   绝对路径越界、`..` 逃逸全部拒绝）⇒ 逐次确认不增加任何保护，只剩摩擦。
	//   为什么是"默认值"而不是运行时启发式：core 不去看路径猜「该不该问」，
	//   名单永远由运行者用这个 flag 整体改写（`--allow-tools=` 空值 = 恢复全 ask）。
	//   ★ 2026-11-04：写入/执行三件（write_file / edit_file / run_command）**已经
	//     有了**，且**刻意不在这里**——它们会改磁盘、跑任意命令，逐次过 ask 才是
	//     ask 门存在的理由。要豁免请自己显式写 `--allow-tools=read_file,...,run_command`，
	//     那是运行者的决定，不是我们的默认值。
	allowTools := flag.String("allow-tools", "read_file,read_image,list_dir,find_files,grep",
		"免 ask 工具名单（逗号分隔）；默认只读五件；`--allow-tools=` = 全部 ask")
	// ★ 2026-12-05：只读命令放行（readonly.go）。默认关 ⇒ 既有路径逐位不变。
	//   与 --allow-tools 的关系：名单是「按工具名全放」，本开关是「按命令内容放」，
	//   两者并存；显式 `--allow-tools=run_command` 仍然全放（精确优先于启发式）。
	autoReadOnlyCmds := flag.Bool("allow-readonly-commands", false,
		"自动放行只读命令（v1 仅 git status/rev-parse/ls-files/log；其余命令仍 ask）")
	// ★ 2026-12-05（协议 v7）：初始权限模式。默认 ask ⇒ 既有行为逐位不变。
	permissionMode := flag.String("permission-mode", permissionAsk,
		"初始权限模式：plan（只读规划）/ ask（默认，逐次确认）/ edit（写文件自动）/ auto（写+常规命令自动，强绑 L1 沙盒，破坏性命令仍 ask）")
	workspace := flag.String("workspace", "", "初始工作区；缺省 = 进程 cwd")
	quiet := flag.Bool("quiet", false, "关闭 stderr 日志")
	resumeID := flag.String("resume", "", "恢复会话 ID（从 .ecdi/sessions/<id> 续接）")
	sessionID := flag.String("session", "", "会话 ID（缺省为 s-real-1）")
	failSummarize := flag.Bool("fail-summarize", false, "测试注入：模拟摘要压缩失败")
	globalMemory := flag.String("global-memory", "", "全局记忆目录（缺省为 exe 同级 data/memory）")
	// ── 协议 v5：子代理（docs/subagent-v5-plan.md）────────────────────
	// ★ 默认**关**（方案原文，且「既有路径逐位不变」是本项目回归基线的前提）。
	//   开启后：hello.caps 增 "agents"、根代理的工具表多一个 `task`。
	//   关闭时 caps / 工具表 / 每个块都多一个字节都不变。
	//   ★ 待用户裁定：是否改成默认开（改这一个 false 即可，B3 会在 GUI 侧
	//     给一个「启用子代理」开关写进 coreArgs，两者取其一）。
	agents := flag.Bool("agents", false, "启用子代理（task 委派）；关闭 = v4 行为，逐字节不变")
	maxAgents := flag.Int("max-agents", 2, "同时运行的子代理上限（≤8）")
	agentMaxTurns := flag.Int("agent-max-turns", 8, "单个子代理的轮数上限")
	agentTimeout := flag.Duration("agent-timeout", 120*time.Second, "单个子代理的墙钟上限")
	// ── L1 沙盒隔离（run_command 保护）──────────────────────────────
	sandboxEnabled := flag.Bool("sandbox", true, "启用 L1 沙盒隔离（Windows Job Object + 特权剥离）；默认开启")
	sandboxMemMB := flag.Int("sandbox-memory-mb", 1024, "L1 沙盒作业内存上限（MB）")
	sandboxMaxProcs := flag.Int("sandbox-max-procs", 32, "L1 沙盒作业最大活跃进程数（防 fork 炸弹）")
	sandboxDropPrivs := flag.Bool("sandbox-drop-privs", true, "是否通过受限令牌剥离管理员/调试高危特权")
	shellMode := flag.String("shell", "auto", "run_command 默认 shell：auto（pwsh→powershell→cmd）| pwsh | powershell | cmd")
	mcpConfig := flag.String("mcp-config", "", "MCP 配置文件路径（缺省在工作区或全局配置目录自动发现）")
	mcpEnv := flag.String("mcp-env", mcpEnvInherit, "MCP stdio 子进程环境：inherit（继承并剔除密钥，默认）| minimal（只留白名单）")
	mcpRespawn := flag.Bool("mcp-respawn", true, "MCP stdio 服务崩溃后按需自动重启（每会话每服务上限 3 次）")
	mcpTimeout := flag.Duration("mcp-timeout", defaultMCPCallTimeout, "单个 MCP 工具调用的默认墙钟上限（0 表示无上限）")
	orchEnabled := flag.Bool("orchestrator", false, "启用双模型规划-实施编排器（Planner 只读规划 + Executor 实施）")
	orchApproval := flag.String("orchestrator-approval", orchApprovalAuto, "编排交接审批模式：auto（自动交接）/ ask（先弹方案确认卡）")
	orchMaxHandoffs := flag.Int("orchestrator-max-handoffs", orchDefaultMaxHandoffs, "单回合内最大阶段交接次数上限（>=1）")
	execProviderID := flag.String("executor-provider-id", "", "实施模型所属提供商 ID（缺省沿用主提供商）")
	execModel := flag.String("executor-model", "", "实施模型名（开启 --orchestrator 时必填）")
	execContext := flag.Int("executor-context", 0, "实施模型上下文容量（token）；0 = 未知")
	execMaxOutput := flag.Int("executor-max-output", 0, "实施模型 max_tokens；0 = 端点默认")
	execThinkingStyle := flag.String("executor-thinking-style", "", "实施模型思考协议风格")
	execThinkingEffort := flag.String("executor-thinking-effort", "", "实施模型思考强度")
	flag.Parse()

	driver := strings.ToLower(strings.TrimSpace(*provider))
	if driver != llmDriverOpenAI && driver != llmDriverScript {
		fmt.Fprintf(os.Stderr, "[ecdi-core] 未知 --provider=%q（可用：openai / script）\n", *provider)
		os.Exit(2)
	}
	normAPIFormat, err := normalizeAPIFormat(*apiFormat)
	if err != nil {
		fmt.Fprintf(os.Stderr, "[ecdi-core] %v\n", err)
		os.Exit(2)
	}
	scenario := ""
	if driver == llmDriverScript {
		normalized, err := normalizeScriptName(*scriptName)
		if err != nil {
			fmt.Fprintf(os.Stderr, "[ecdi-core] %v\n", err)
			os.Exit(2)
		}
		scenario = normalized
	}

	normShell, err := normalizeShellMode(*shellMode)
	if err != nil {
		fmt.Fprintf(os.Stderr, "[ecdi-core] %v\n", err)
		os.Exit(2)
	}
	setSandboxConfig(SandboxConfig{
		Enabled:        *sandboxEnabled,
		MemoryLimitMB:  *sandboxMemMB,
		MaxProcesses:   *sandboxMaxProcs,
		DropPrivileges: *sandboxDropPrivs,
		Shell:          normShell,
	})
	// MCP 运行期开关：坏值拒绝启动（静默回落会让「我明明写了 minimal」变成谎言）。
	envMode, err := normalizeMCPEnvMode(*mcpEnv)
	if err != nil {
		fmt.Fprintf(os.Stderr, "[ecdi-core] %v\n", err)
		os.Exit(2)
	}
	setMCPOptions(mcpRuntimeOptions{EnvMode: envMode, Respawn: *mcpRespawn})

	// 密钥：参数优先，环境变量兜底；openai 驱动都空 = 拒绝启动（script 不需要）。
	secret := *key
	keySource := "flag"
	if secret == "" {
		secret = os.Getenv("ECDI_CORE_KEY")
		keySource = "env"
	}
	missing := []string{}
	if driver == llmDriverOpenAI {
		if strings.TrimSpace(*baseURL) == "" {
			missing = append(missing, "--base-url")
		}
		if strings.TrimSpace(*model) == "" {
			missing = append(missing, "--model")
		}
		if secret == "" {
			missing = append(missing, "--key（或环境变量 ECDI_CORE_KEY）")
		}
	}
	if len(missing) > 0 {
		fmt.Fprintf(os.Stderr, "[ecdi-core] 缺少必填参数：%s —— 不猜测、不带病运行\n", strings.Join(missing, " / "))
		os.Exit(2)
	}

	// 初始工作区：显式指定优先；校验失败 = 启动失败（不静默换目录——
	// 静默替换正是协议 §3.9 存在要禁止的「猜测」）。
	if ws := strings.TrimSpace(*workspace); ws != "" {
		norm, err := wire.NormalizeWorkspace(ws)
		if err != nil {
			fmt.Fprintf(os.Stderr, "[ecdi-core] --workspace 不可用：%v\n", err)
			os.Exit(2)
		}
		if err := os.Chdir(norm); err != nil {
			fmt.Fprintf(os.Stderr, "[ecdi-core] --workspace 切换失败：%v\n", err)
			os.Exit(2)
		}
	}

	// 日志器持有密钥做**全局遮蔽**（wire.NewLogger：每条日志格式化后统一过一遍，
	// 不靠「打日志时记得遮」的纪律——那种纪律迟早会在某个新日志点失效）。
	logf := wire.NewLogger("[ecdi-core] ", *quiet, secret, *key)
	if driver == llmDriverScript {
		logf("provider: script (%s); credentials not required", scenario)
	} else {
		// 凭据**在场性**日志（运营诊断用）：只记长度与来源，值由上面的遮蔽器兜底。
		logf("credential: %s (len=%d, source=%s)",
			map[bool]string{true: "present", false: "absent"}[secret != ""], len(secret), keySource)
	}

	// ★ P3.6：多提供商注册表——GUI 为配置里每一家注入
	//   ECDI_PROVIDER_<SAN>_URL / _KEY / _ID（SAN = sanitizeProviderID）。
	//   密钥仍走启动环境层（D5）：不经协议、不经命令行、不经文件。
	providerEnv := map[string]llmConfig{}
	for _, kv := range os.Environ() {
		// ★ 后缀判断必须对**名字**做，不对整行做——整行是 "NAME=value"，
		//   它的尾部是 value（首个版本在这里查 "_URL"，永远查不到，注册表恒空）。
		const prefix = "ECDI_PROVIDER_"
		const urlSuffix = "_URL"
		eq := strings.Index(kv, "=")
		if eq < 0 || !strings.HasPrefix(kv[:eq], prefix) ||
			!strings.HasSuffix(kv[:eq], urlSuffix) {
			continue
		}
		san := kv[len(prefix) : eq-len(urlSuffix)]
		id := os.Getenv(prefix + san + "_ID")
		if id == "" {
			id = strings.ToLower(san)
		}
		base := os.Getenv(prefix + san + "_URL")
		key := os.Getenv(prefix + san + "_KEY")
		if base == "" || key == "" {
			continue
		}
		// ★ 2026-10-27：模型名也随环境注入。此前这里恒写 `Model: ""`——切到
		//   非初始提供商后 pc.Model 是空串，请求体里 `"model": ""` 端点必报错，
		//   等于「切得过去、用不了」。`model` 消息现在也能覆盖它（§4），但 env
		//   是「切过去就能用」的那条路：老 GUI 不发 model 字段时它是唯一来源。
		providerEnv[id] = llmConfig{BaseURL: base,
			APIFormat:      strings.TrimSpace(os.Getenv(prefix + san + "_API_FORMAT")),
			Model:          os.Getenv(prefix + san + "_MODEL"),
			Key:            key,
			ThinkingStyle:  os.Getenv(prefix + san + "_THINKING_STYLE"),
			ThinkingEffort: os.Getenv(prefix + san + "_THINKING_EFFORT")}
	}
	logf("provider registry from environment: %d entr%s", len(providerEnv),
		map[bool]string{true: "y", false: "ies"}[len(providerEnv) == 1])

	// ★ L1 沙盒启动自检（2026-11-21）：一次 echo，把「沙盒起不来」在 hello 之后说出来。
	//   失败**不阻止启动**（只读工具仍然可用，运行者也可能明知故犯地用 --sandbox=false），
	//   但必须可见——理由见 sandbox.go sandboxSelfCheck 的病历。测试构造的 session
	//   不走这里，所以既有用例的时序与输出逐位不变。
	if err := sandboxSelfCheck(getSandboxConfig()); err != nil {
		logf("sandbox self-check FAILED: %v", err)
		setSandboxProbeErr(err)
	} else {
		logf("sandbox self-check ok")
	}

	// ★ 未知档位**启动即拒**（必须在 newSession 之前：不能等拉起 MCP、发出 hello 才退出；
	//   拼错的 `--permission-mode=edti` 若被当成 ask，用户会以为自己在自动档、实际每条都在弹窗，反之更危险）。
	if !validPermissionMode(*permissionMode) {
		fmt.Fprintf(os.Stderr, "[ecdi-core] 未知权限模式 %q（只认 plan / ask / edit / auto）\n", *permissionMode)
		os.Exit(2)
	}
	if *permissionMode == permissionAuto {
		if ok, why := autoSandboxReady(); !ok {
			fmt.Fprintf(os.Stderr, "[ecdi-core] %s\n", why)
			os.Exit(2)
		}
	}

	lines := make(chan wire.StampedLine, 64)
	var curState atomic.Int32
	curState.Store(wire.CodeIdle)
	go wire.ReadStdin(lines, &curState, logf)

	if driver == llmDriverScript && strings.TrimSpace(*model) == "" {
		*model = "script-" + scenario
	}
	primaryCfg := llmConfig{Driver: driver, APIFormat: normAPIFormat, Script: scenario, BaseURL: *baseURL, Model: *model, Key: secret,
		ProviderID: *providerID, Context: *contextTokens, MaxOutput: *maxOutput,
		ThinkingStyle: *thinkingStyle, ThinkingEffort: *thinkingEffort}

	var ocfg orchConfig
	if *orchEnabled {
		appMode := strings.ToLower(strings.TrimSpace(*orchApproval))
		if !validOrchApproval(appMode) {
			fmt.Fprintf(os.Stderr, "[ecdi-core] 未知 --orchestrator-approval=%q（只认 auto / ask）\n", *orchApproval)
			os.Exit(2)
		}
		if *orchMaxHandoffs < 1 {
			fmt.Fprintf(os.Stderr, "[ecdi-core] --orchestrator-max-handoffs 必须 >= 1（got %d）\n", *orchMaxHandoffs)
			os.Exit(2)
		}
		exModel := strings.TrimSpace(*execModel)
		if exModel == "" {
			fmt.Fprintf(os.Stderr, "[ecdi-core] 开启 --orchestrator 时必须指定 --executor-model\n")
			os.Exit(2)
		}
		exProvID := strings.TrimSpace(*execProviderID)
		var exCfg llmConfig
		if exProvID == "" || exProvID == primaryCfg.ProviderID {
			exCfg = primaryCfg
			if exProvID != "" {
				exCfg.ProviderID = exProvID
			}
		} else if pc, ok := providerEnv[exProvID]; ok {
			exCfg = pc
			exCfg.Driver = driver
			exCfg.ProviderID = exProvID
		} else {
			san := sanitizeProviderID(exProvID)
			found := false
			for id, cand := range providerEnv {
				if sanitizeProviderID(id) == san {
					exCfg = cand
					exCfg.Driver = driver
					exCfg.ProviderID = id
					found = true
					break
				}
			}
			if !found {
				fmt.Fprintf(os.Stderr, "[ecdi-core] 未找到 --executor-provider-id=%q 对应的提供商环境变量配置\n", exProvID)
				os.Exit(2)
			}
		}
		exCfg.Model = exModel
		exCfg.Context = *execContext
		exCfg.MaxOutput = *execMaxOutput
		exCfg.ThinkingStyle = strings.TrimSpace(*execThinkingStyle)
		exCfg.ThinkingEffort = strings.TrimSpace(*execThinkingEffort)
		if exCfg.Driver == llmDriverOpenAI && (strings.TrimSpace(exCfg.BaseURL) == "" || strings.TrimSpace(exCfg.Key) == "") {
			fmt.Fprintf(os.Stderr, "[ecdi-core] 实施模型提供商 %q 缺少 BaseURL 或 API Key\n", exCfg.ProviderID)
			os.Exit(2)
		}
		ocfg = orchConfig{
			enabled:     true,
			approval:    appMode,
			maxHandoffs: *orchMaxHandoffs,
			executor:    exCfg,
		}
	}

	s, err := newSessionWithOrch(
		primaryCfg,
		strings.Split(*allowTools, ","), providerEnv, *resumeID, *sessionID, *workspace, *globalMemory, *failSummarize,
		agentOpts{on: *agents, maxParallel: *maxAgents, maxTurns: *agentMaxTurns, timeout: *agentTimeout},
		*mcpConfig, *mcpTimeout,
		permConfig{mode: *permissionMode, autoReadOnlyCmds: *autoReadOnlyCmds},
		ocfg,
		lines, &curState, logf, os.Stdout)
	if err != nil {
		fmt.Fprintf(os.Stderr, "[ecdi-core] %v\n", err)
		os.Exit(2)
	}
	if err := s.run(); err != nil {
		logf("fatal: %v", err)
		os.Exit(1)
	}
}
