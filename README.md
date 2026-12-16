# ECDI_fake_harness

> **一个真能拿来干活的原生桌面 Agent GUI，同时也是 [ECDI](https://github.com/momoya-zh/ECDI) 的外部评估与能力需求账本。**

[快速开始](#快速开始) · [架构](#架构一眼看懂) · [核心能力](#核心能力与边界) · [文档导航](#仓库结构与文档导航) · [验证体系](#验证体系与评估数据) · [当前状态](#当前状态与下一步) · [编码约定](#编码约定)

- **它是什么**：零第三方依赖的 Go Agent 运行时（`ecdi-core`）+ 基于 [ECDI](https://github.com/momoya-zh/ECDI) 的原生 Windows C++20 桌面客户端（`harness_gui`），两侧通过版本化 JSONL 协议解耦、不共享内存。
- **为什么名字里带 `fake`**：仓库起步时只有脚本化回放的假 Core（`fake-core`）；如今 `fake-core` 已退为确定性回归对照臂，真 Agent 运行在 [`core/cmd/ecdi-core`](core/cmd/ecdi-core)。
- **两个第一等目标**：① 为 ECDI 产出客观的外部消费评估数据与能力需求账本；② 做一个真正可用的 Agent 桌面端（详情见 [`docs/positioning.md`](docs/positioning.md)）。

### 30 Seconds in English

A **tool-using LLM agent runtime in Go** (`ecdi-core`): multi-protocol LLM codecs (`openai-chat`, `openai-responses`, `anthropic`), streaming tool-call aggregation, `ask` / `ask_user` / `propose_plan` gates with unified diff previews, workspace-pinned file tools, SSRF-hardened `web_fetch` & multimodal `read_image`, turn-level file checkpoints & rollback, a Windows L1 command sandbox (Job Object + restricted token), parallel sub-agents, background jobs with incremental output, an MCP host (stdio + Streamable HTTP + legacy SSE), multi-provider switching with Windows Credential Manager storage, and a credential-free `--provider=script` mode. ~19.0k non-test lines of Go (43 files, plus 29 test files), **zero third-party dependencies**.

The client (`harness_gui`) is a native Windows C++20 desktop app built externally against **ECDI**. The two halves communicate over a **versioned JSONL protocol** (`v7`, invariants `I1–I18`, executable validator). A scripted `fake-core` drives the exact same client for deterministic regression — **49 GUI probes, 38 protocol fixtures, and 162 archived eval readings** under [`evals/`](evals/).

**Honest limits:** Building `harness_gui` from source requires a self-built ECDI install prefix (`find_package(ECDI CONFIG REQUIRED)`, not vendored). Prebuilt Windows x64 binaries ([`docs/release-v0.1.0.md`](docs/release-v0.1.0.md)) avoid MSVC/ECDI setup, while live model runs require an OpenAI-compatible endpoint and API key. Protocol validation, Go tests, and `--provider=script` need neither ECDI nor an API key.

---

## 架构一眼看懂

```text
                    JSONL v7（1 行 = 1 JSON，I1–I18）
┌───────────────────────────┐   stdin / stdout 管道   ┌───────────────────────────────┐
│  harness_gui.exe          │ ◄─────────────────────► │ ChildSource: ecdi-core.exe    │
│  (C++20 / ECDI 原生桌面端) │                         │ 真模型 / --provider=script    │
│                           │ ◄─────────────────────► │ ChildSource: fake-core.exe    │
│  · 同一套渲染与交互逻辑   │                         │ 确定性脚本回放对照（不调模型）│
│  · 不共享内存、仅读协议流 │ ◄────────────────────── │ ReplaySource: fixtures/*.jsonl│
└───────────────────────────┘        只读回放         └───────────────────────────────┘
```

| 是 | 不是 |
|---|---|
| ECDI 的**外部消费者**：通过 `find_package(ECDI CONFIG REQUIRED)` 链接 `ECDI::ECDI` | 不是 ECDI 的一部分，不随框架源码一起构建 |
| **协议先于实现**：[`protocol/`](protocol/) 是唯一契约，GUI 只看协议流即可运行 | 不是「先写实现、事后补协议」的耦合演示 |
| `fake-core`（确定性回归对照）与 `ecdi-core`（真 Agent）**协议相同、二进制可互换** | `fake-core` 不是 Agent 本体，仓库也不是假实现 |
| 面向日常工作的原生桌面 Agent 客户端（单机单用户） | 不是云端托管 SaaS 或商业承诺产品 |
| 独立评估产线（[`evals/`](evals/) 落盘机器可读读数）与可实用软件 | 不是只做功能展示的 `ECDI/examples/` |

> **仓库铁律**：任何对 ECDI 框架的修改都不在本仓库完成——这里只负责登记需求、提供受控对照证据与判定归属（详见 [`docs/ecdi-capability-requests.md`](docs/ecdi-capability-requests.md)）。

---

## 快速开始

### A. 5 分钟零门槛体验（无需 MSVC / ECDI / API Key）

只验证协议、Go 运行时与无凭据真工具链路，直接运行：

```bat
python protocol/validate.py
cd core && go test ./... && go build -o bin/ecdi-core.exe ./cmd/ecdi-core && cd ..
python tools/script-smoke/drive.py
```

`validate.py` 退出码表示未符合预期的夹具数（`0` 为全绿；38 份夹具中 17 份 `hostile` 必须触发违规才算通过）。

> 不想配置 MSVC 和 ECDI 编译桌面端？可使用 [`tools/make-dist.py`](tools/make-dist.py) 构建（或获取）预编译 Windows x64 压缩包，解压即可通过 `--replay` 或 `--provider=script` 体验完整 GUI。打包与运行说明见 [`docs/release-v0.1.0.md`](docs/release-v0.1.0.md) 与 [`docs/release-notes-v0.1.0.md`](docs/release-notes-v0.1.0.md)。

### B. 从源码构建（GUI + 双 Core）

**1. 准备 ECDI 安装前缀**（`third_party/ecdi` 已在 `.gitignore` 中，需从 ECDI 仓库先安装）：

```bat
rem 在 ECDI 仓库内执行（需产出安装前缀 lib/cmake/ECDI/，仅 build 不 install 无法消费）
cmake -S . -B build
cmake --build build --config Release
cmake --install build --config Release --prefix <此仓库>/third_party/ecdi
```

**2. 构建桌面客户端**（在已激活 `vcvars64.bat` 的 MSVC x64 终端执行）：

```bat
cmake -S gui -B gui/build -G Ninja -DCMAKE_BUILD_TYPE=Release -DECDI_PREFIX=third_party/ecdi
cmake --build gui/build
```

> Ninja 为单配置生成器，不传 `--config`；`ECDI_PREFIX` 默认即为 `third_party/ecdi`；产物位于 `gui/build/harness_gui.exe`。

**3. 构建双 Core**（`core/bin/` 已在 `.gitignore` 中，零第三方 Go 依赖）：

```bat
cd core
go build -o bin/ecdi-core.exe ./cmd/ecdi-core
go build -o bin/fake-core.exe .
cd ..
```

### C. 常用运行方式

- **直接启动（用户模式）**：双击 `harness_gui.exe` 读取 `%APPDATA%\ecdi-fake-harness\config.json`（首次启动显示设置引导面板，且必须初始化**默认工作区**；普通启动不再把 GUI 所在目录当作默认工作区）。API Key 仅保存在 Windows 凭据管理器，配置文件类型层面不包含密钥；可用 `--config <path>` 指定隔离配置。界面默认处于**用户模式**，按 `Ctrl+Shift+D` 或通过中栏 `···` 菜单可切换**开发者模式**。
- **零凭据真工具试跑（`--provider=script`）**：走真 Agent 循环、真实文件读写、`ask` 门与后台作业，不是静态回放：
  ```bat
  harness_gui.exe --core core/bin/ecdi-core.exe --core-args "--provider=script --workspace=."
  harness_gui.exe --core core/bin/ecdi-core.exe --core-args "--provider=script --script=job --workspace=."
  ```
- **命令行直连真实模型**：推荐通过环境变量 `ECDI_CORE_KEY` 传入密钥，避免进入命令行历史：
  ```bat
  set ECDI_CORE_KEY=sk-...
  harness_gui.exe --core core/bin/ecdi-core.exe --core-args "--base-url=https://your-endpoint/v1 --model=your-model --agents"
  ```
  > 注：无参启动 GUI 会自动注入 `--agents`；命令行手动传 `--core-args` 时需显式带上。`--core-args` 按空格切分参数，请使用 `--flag=value` 写法。
  >
  > 少点确认：加 `--allow-readonly-commands` 只放行 git 的四个只读查询（`status` / `rev-parse` / `ls-files` / `log`），其余命令、管道与重定向照旧弹窗（判据见 `docs/P3-real-core-spec.md` §4.3.1）。
- **夹具回放与假 Core 压测**：
  ```bat
  harness_gui.exe --replay protocol/fixtures/demo-session.jsonl --instant --out eval.json
  harness_gui.exe --core core/bin/fake-core.exe --core-args "--speed=0.2" --auto-prompt "hello" --auto-close 8000
  ```
  `--replay` 支持 `--instant`（稳态渲染）与 `--timed`（按 `ts` 流式回放）；`fake-core` 为被动响应模式，live 用例需带 `--auto-prompt`，需要输出 `--out` 摘要时请配合 `--auto-close` 让程序正常退出。`fake-core` 另提供 `--burst`（突发队列压测）与 `--protocol`/`--caps`（版本与能力门测试）。

---

## 核心能力与边界

### Agent Core（[`core/cmd/ecdi-core`](core/cmd/ecdi-core)，Go，零第三方）

| 能力 | 落点 | 行为与边界 |
|---|---|---|
| **多协议与工具循环** | `llm*.go` / `session.go` / `agent.go` | 支持 `openai-chat` / `openai-responses` / `anthropic` 三协议编解码与流式 `tool_calls` 聚合，支持单轮多工具调用；遇 HTTP/2 协议/帧错误自动降级 HTTP/1.1 重试 |
| **双模型编排器** | `orchestrator.go`（协议 v7 §3.17） | `--orchestrator` 开启规划-实施闭环：Planner 只读调研/设计并经 `handoff_to_executor` 交接给 Executor 实施（支持 `auto` 自动交接或 `ask` 先弹方案确认卡），Executor 遇阻可调 `request_replan` 退回 Planner 复核（受 `--orchestrator-max-handoffs` 上限保护）；共享主历史并在跨模型切换时自动清洗 `thinking` / `signature` |
| **权限模式** | `permission.go`（协议 v7 §3.15） | `plan` / `ask` / `edit` / `auto` 四档，运行期可切（仅 `idle`，GUI 排队）：`plan` 只读裁表并硬拒写/命令/MCP；`edit` 只放行工作区内非 `.git/` 写工具；`auto` 强绑 L1 沙盒 + 工作区 `cwd` + 破坏性/越界命令词法护栏（命中仍 ask，MCP 仍 ask）；默认值存 `config.json`（v6），新会话按它拉起 core |
| **澄清、方案与网页/识图** | `ask_user.go` / `propose_plan.go` / `web_fetch.go` / `read_image.go` | `ask_user` 结构化澄清卡（`clarify`）；`propose_plan` 方案确认卡（`plan`，批准后 `askId` 轮内切档）；`web_fetch` 带 SSRF 防护的网页抓取；`read_image` 多模态图片读取与像素封顶 |
| **检查点与变更追踪** | `session.go` / `diff.go`（协议 v7 §3.16） | 回合级文件检查点（`checkpoint` created/rollback），按栈序倒序撤销 `write_file`/`edit_file` 变更并检测外部漂移（`drifted`，`force:true` 可覆盖） |
| **待办清单** | `todo.go`（协议零改动） | `todo_write` 整表覆盖（`pending` / `in_progress` / `completed`，≤50 项，`[]` = 清空）；**免 ask**且不进 `--allow-tools` 默认名单（纯显示，不扩大授权面）；非法输入整批 `ok:false`（`null` ≠ `[]`）；**core 零状态**——唯一真相是最后一条合法调用的 `args` |
| **工作区记忆** | `memory_tools.go`（协议 v7 §3.18） | `memory_search` / `memory_read` 只读免 ask；`memory_save` / `memory_delete` 受 ask 门控（`edit` / `auto` 档自动写入并纳入回合检查点）；**纯工作区作用域**（`<ws>/AGENTS.md` 只读 + `<ws>/.ecdi/memory/` 可写，跨工作区隔离）；常驻层 `AGENTS.md` + `MEMORY.md`（受 `contextLimit × 10%` 预算约束，超限整份跳过）+ 按需专题层 `topics/<slug>.md`（frontmatter + `refs` 过时标黄）；写入原子同步 `MEMORY.md` 受控索引区并保留手写段落（详见 [`docs/workspace-memory-plan.md`](docs/workspace-memory-plan.md)） |
| **会话定时器** | `timers.go`（协议 v7 §3.19） | `schedule_timer` / `timer_list` / `timer_cancel`（控制工具不过 ask）；一次性定时器 1–86400 秒、并发 ≤8、仅会话内存（退出 / 冻结即取消）；到期只在 `idle` 注入 `[定时触发 <id>]` prompt，`running` / `waiting` 期间排队（不违反 I3）；取消原因 `tool` / `user` / `session_closed` |
| **ask 权限门** | `tools.go` | 只读四件（`read_file` / `list_dir` / `find_files` / `grep`）默认免 ask，`--allow-tools` 可改写名单（`--allow-tools=` 恢复全 ask），写工具与命令留门内；`--allow-readonly-commands` 可再放行只读 git 查询（`status` / `rev-parse` / `ls-files` / `log`，纯字符串白名单、fail-closed），其余命令仍 ask；提案卡附 unified diff 与完整作用域 |
| **路径约束** | `tools.go` | 按解析后的真实路径钉在工作区内，拒绝 `..` 逃逸、根外绝对路径及指向外部的符号链接 / junction |
| **L1 命令沙盒** | `sandbox_windows.go` | Windows 下 `run_command` 默认进 Job Object + 受限令牌（整树强杀、内存 ≤1GB、进程 ≤32、特权剥离、fail-closed）；仅 `--sandbox=false` 可显式降级；非 Windows 退守进程组 |
| **子代理委派** | `agent.go`（协议 v5 `--agents`） | `task` 工具，并行 ≤8（默认 2）、每代理 8 轮 / 120s、深度固定 1、上下文隔离（主历史只落一条结论）、**委派即授权**、子代理拿不到 MCP 外部工具 |
| **后台长任务** | `jobs.go`（协议 v6） | `run_command` 后台模式 + `job_output` / `job_kill` / `job_list`（控制工具不过 ask）；256KB 环窗、并发 4、30min 上限（结束即停 timer、已结束作业最多保留 32 条）、Windows GBK 控制台输出自动转 UTF-8、会话退出全杀；作业完整输出落盘 `.ecdi/jobs/<session>/<id>.log` 并经 `transcriptPath` 上报（单作业 16MB 上限，GUI 可打开完整转录预览） |
| **MCP Host** | `mcp*.go` | 支持 stdio JSON-RPC 2.0、Streamable HTTP（`2025-06-18`）与 legacy HTTP+SSE；三级配置发现（`--mcp-config` → `<ws>/.ecdi/mcp.json` 或 `<ws>/mcp.json` → `%APPDATA%\ecdi-fake-harness\mcp.json`）；工具名 `mcp__<srv>__<tool>`（含名称/schema 规约防 400）、默认全过 ask、24KB 输出上限、`--mcp-timeout`（默认 60s）与服务级 `timeout`、取消真发 `notifications/cancelled`、崩溃按需重启 ≤3 次、`--mcp-env=minimal`、`tools/list_changed` 热更新（详见 [`docs/mcp-host-plan.md`](docs/mcp-host-plan.md)）；`mcp_reload` 按当前工作区 / 全局配置热重载（权威 `t:"mcp"` 状态 + `[MCP]` 提示，非 `idle` 时 GUI 排队） |
| **多提供商热切换** | `session.go`（协议 v4） | 支持多家 OpenAI 兼容端点与上下文/输出挡位；输出中排队、本轮结束后切换不丢历史；密钥只进 Windows 凭据管理器（`ECDI.FakeHarness.v1.Provider.<id>`） |
| **上下文与会话** | `session.go` / `core/internal/{memory,contextlog}` | 三级压缩（旧工具载荷折叠 → LLM 摘要 → 确定性兜底）；会话持久化、启动恢复、归档与冻结时钟 |
| **无凭据演示驱动** | `main.go`（`--provider=script`） | 复用真 agent 循环、`ask` 门与真实工具/后台作业（`demo` / `job` 剧本），不伪造工具结果 |

### 桌面客户端（[`gui/`](gui/)，C++20 / ECDI）

| 模块 | 能力 |
|---|---|
| **转录与富内容** | 流式增量渲染；Design System v2.1（Slate + Indigo）；Markdown 块级（标题 / 代码块 `TextSpan` 语法高亮 / 列表 / 引用 / 分隔线 / 表格）+ 行内**粗体 · 斜体 · 删除线 · 行内 code（带底色）· 链接（点击打开）** + **脚注** + **`$…$` 行内公式与 `$$…$$` 二维公式**；思维链默认折叠；回答结束后**回合级折叠**（`› 已完成 · N 步 · X.Xs`，展开/收起行数不变）；正文可选中复制（`--selectable-rows`）及按块 / 全部复制 |
| **输入与审批交互** | **版心对齐的单行浮卡输入区**（随正文版心同宽、折行自动长高、按钮并排底对齐、提示行外置卡片下方）；文件导入暂存与**多模态图片粘贴/缩略图**（最多 4 张、像素封顶、>10MB 或无工作区拒绝）；`ask` 提案卡（unified diff + 作用域 + 审批留痕）、`clarify` 澄清卡与 `plan` 方案确认卡；顶栏模型 / 思考 chip 切换（窄窗 `<1000px` 自动收起思考 chip）与上下文用量环；全局快捷键（`Ctrl+B` 侧栏 / `Ctrl+I` 检视栏 / `Ctrl+,` 设置 / `Ctrl+N` 新建 / `Ctrl+M` 模型 / `Ctrl+Shift+D` 视图模式 / `Esc` 逐层退出） |
| **多会话与检视** | 多会话创建、切换、归档、删除与持久化恢复（含 ID 白名单与路径穿越防护）；工作区租约、真实目录列表与文件只读预览；**变更文件 Diff 审阅抽屉与回合级检查点回退**；子代理缩进与连续归属轨道 + 检视栏代理 / MCP / 模型 / 记忆 / 后台与定时卡（作业转录预览、定时器取消）；设置面板内置 **MCP 管理页**（工作区 / 全局两作用域、预置、JSON 导入、启停删，保存并热重载）；浅色 / 深色运行期整树重建；**用户模式 ↔ 开发者模式**分流；最小窗口尺寸 880×460（框架拦截不回弹） |
| **会话生命周期** | 关闭窗口 / 关闭会话前守卫：有运行中后台任务、子代理、未触发定时器、等待确认或仍在流式输出时弹确认层（`Esc` 取消，`仍然关闭` 强制放行）；后台作业行可打开完整转录预览（`[转录]` 徽标） |
| **权限档位** | 输入卡下方提示行最左的 `模式：规划` / `写入：需确认` / `写入：自动` / `模式：全自动`——仅在 core 声明 `caps.permission` 时出现；点击弹出 4 档浮层 → `mode` 请求 → **收到确认后**才改文案（不乐观更新）；设置面板可配「默认权限模式」「只读 git 命令自动放行」与「运行中次级折叠默认（`b1`/`b2`）」 |
| **待办与次级折叠** | 输入卡上方按需停靠的浮动待办条（T2：不用即隐，流内合法 `todo_write` 隐去、非法保留可见）；按 Agent Step 切分的次级折叠（方案 B：已完成步默认收起，当前步默认 `b1` 展开 / 可配 `b2` 收起，未决 `ask` 永不隐藏），嵌套于一级回合折叠内 |
| **异步管线与可观测性** | 读线程经 `Application::PostToUi` 异步唤醒（UI 线程阻塞 `0µs`，取代旧 8ms 轮询）；`seq` 缺口（I4）与未知 `kind`（I8）显式提示；内建 49 个 `--*-probe` 机读探针与活树指针不变量校验 |

### 协议要点与信任模型（JSONL v7）

- **分帧与信封**：每行一个 JSON 对象并以 `\n`（LF）结尾，EOF 截断末行必须报错；信封为 `{t, seq, ts}`，双向 `seq` 独立从 0 严格递增。
- **7 种 `kind` 与作者权**：`user` / `assistant` / `reasoning` / `tool_call` / `tool_result` / `system` / `error`。core 是规范转录的唯一作者；GUI 本地待确认气泡通过同一 `client_id` 原位确认（`user` 块支持 `images` 附图，至多 4 张工作区相对路径）。
- **关键不变量（I1–I18）**：**I4**（`seq` 缺口显式报「消息丢失」，核心评估钩子）、**I8**（未知 `kind` 中性渲染，不伪装语义）、**I9/I10**（v3 `client_id` 唯一性、`images` 上限与工作区租约应答）、**I12/I13**（v5 子代理生命周期与 `parent` 指向）、**I14**（v6 后台作业 `start/output/end` 序）、**I15**（v7 权限模式请求/确认：`id` 唯一、仅 `idle` 或带 `askId` 推送、失败必带原因）、**I16**（v7 检查点 `created`/`rollback` 序与 `idle` 回退门控）、**I17**（v7 `orchestrator` 阶段切换 `phase` / `provider` / `model` 合法性）、**I18**（v7 定时器：`id` 唯一、`create` 必带正整数 `delaySeconds` 与非空 `prompt`、`fire` / `cancel` 只在 `create` 后至多一次、`cancel.reason` ∈ `tool` / `user` / `session_closed`、每个定时器必须收尾）。
- **版本门控（`kProtocolMaxSupported = 7`）**：高于上限拒连并停止消费；低于上限兼容；缺失可选 `caps`（如 `workspace` / `agents` / `model` / `timers`）仅隐藏对应交互，不拒连。
- **信任模型（诚实边界）**：`PROTOCOL.md` 是**渲染契约**而非安全边界；`ask` 权限门是**人在环控制（合作性契约）**而非安全防线；命令隔离由 L1 沙盒（Windows Job Object + 受限令牌）与宿主环境共同承担（详见 [`docs/positioning.md`](docs/positioning.md) §4）。

---

## 仓库结构与文档导航

| 目录 | 职责与规模 |
|---|---|
| [`protocol/`](protocol/) | **唯一协议契约**：[`PROTOCOL.md`](protocol/PROTOCOL.md)（v7，I1–I18）+ `fixtures/`（**38 份**夹具：21 正向 + 17 hostile）+ [`validate.py`](protocol/validate.py) + 4 个确定性生成脚本 |
| [`gui/`](gui/) | 独立 CMake 工程 `harness_gui`——ECDI 外部消费者；**90 个源文件 / ~55.0k 行**（按主题拆分） |
| [`core/`](core/) | [`cmd/ecdi-core`](core/cmd/ecdi-core) + `internal/{wire,memory,contextlog}` = **真 Core**（**~19.0k 行非测试 Go（43 文件）+ 29 份测试文件**）；根目录 `*.go` = **假 Core**（**~1k 行 / 3 文件**） |
| [`evals/`](evals/) | **162 份**轮级机器可读 JSON 评估读数（唯一正式归档落点；临时调试读数在 gitignored `.scratch/`） |
| [`docs/`](docs/) | 定位、规格、设计系统、专项方案、能力账本与 HTML 原型 |
| [`tools/`](tools/) | 回归门、冒烟脚本、质量矩阵、pre-commit 检查、打包与崩溃 `.map` 符号化工具 |

### 文档导航

| 主题 | 文档 |
|---|---|
| 项目定位与信任模型 | [`docs/positioning.md`](docs/positioning.md) |
| **ECDI 能力需求与缺陷账本（唯一权威）** | [`docs/ecdi-capability-requests.md`](docs/ecdi-capability-requests.md)（v5.29） |
| JSONL 协议规范（v7，I1–I18） | [`protocol/PROTOCOL.md`](protocol/PROTOCOL.md) |
| 真 Agent Core 规格（工具 / ask / 无参启动 / 多提供商） | [`docs/P3-real-core-spec.md`](docs/P3-real-core-spec.md) |
| GUI 实现、可用性规划与设计系统 | [`docs/P1-gui-implementation-spec.md`](docs/P1-gui-implementation-spec.md) · [`docs/P1.5-child-process-spec.md`](docs/P1.5-child-process-spec.md) · [`docs/P4-gui-usability-plan.md`](docs/P4-gui-usability-plan.md) · [`docs/design-system.md`](docs/design-system.md) · [`docs/variant-c-ecdi-mapping.md`](docs/variant-c-ecdi-mapping.md) |
| 专项技术方案 | [`docs/mcp-host-plan.md`](docs/mcp-host-plan.md) · [`docs/subagent-v5-plan.md`](docs/subagent-v5-plan.md) · [`docs/background-job-plan.md`](docs/background-job-plan.md) · [`docs/l1-sandbox-plan.md`](docs/l1-sandbox-plan.md) · [`docs/ask-proposal-plan.md`](docs/ask-proposal-plan.md) · [`docs/rich-content-plan.md`](docs/rich-content-plan.md) · [`docs/overlay-migration-plan.md`](docs/overlay-migration-plan.md) · [`docs/vector-icons.md`](docs/vector-icons.md) · [`docs/session-persistence-decisions.md`](docs/session-persistence-decisions.md) |
| Agent 质量评估与发布打包 | [`docs/agent-quality-eval.md`](docs/agent-quality-eval.md) · [`docs/release-v0.1.0.md`](docs/release-v0.1.0.md) · [`docs/release-notes-v0.1.0.md`](docs/release-notes-v0.1.0.md) |
| GUI 交互原型与机器向逐轮台账 | [`docs/prototype/`](docs/prototype/) · [`status.txt`](status.txt) |

---

## 验证体系与评估数据

| 命令 | 覆盖范围 |
|---|---|
| `python protocol/validate.py` | 校验 38 份夹具与 I1–I18 不变量（hostile 必须触发至少一条违规） |
| `python tools/regress.py` | 全量回归门：夹具结构基线（只钉 `blocks/deltas/messages`）+ **49 个 GUI 探针** + live 各臂 + 各类冒烟；缺二进制记 `SKIP` 不记 `PASS`，探针分 `PASS` / `designed-red` / `skipped-*` / `INSTRUMENT` / `UNEXPECTED` |
| `python tools/script-smoke/drive.py` | 无凭据真 `ecdi-core` 冒烟（`--provider=script`，40 条断言 + 负对照） |
| `python tools/mcp-smoke/drive.py` | 真链路 MCP 冒烟（stdio + Streamable HTTP + legacy SSE，A–H 八臂 119 条断言） |
| `python tools/agent-eval/drive.py` | 16 任务端到端质量读数矩阵 + 5 条负对照变异体（支持 mock 校准与 `--mode=live`） |
| `python tools/precommit-check.py` | 提交前核对：BOM 相对 `HEAD` 零漂移、禁入目录/残留锁、`validate.py` 与产物时间戳 |

[`evals/`](evals/) 目录已归档 **162 份**轮级 JSON 读数（涵盖拆分指纹、P4 各相、REQ-03 异步对照、v5 子代理、ask 提案卡、MCP、协议臂、质量矩阵校准与真模型基线等）；中间调试读数仅保留在 `.scratch/`（gitignored）。

<details>
<summary>展开查看：49 个 GUI 探针（--*-probe）与模式开关</summary>

所有探针默认全关（关闭时既有路径逐位不变）：

| 探针 | 校验内容 |
|---|---|
| `--agent-probe` | 子代理缩进 / 归属竖线 / 代理卡（v5，含无 agent 与缺 cap 负对照） |
| `--answer-probe` | `ask` 决定入模型（重建后答案不丢） |
| `--async-probe` | REQ-03：`PostToUi` 唤醒投递 vs 轮询 A/B 读数（live） |
| `--checkpoint-probe` | 变更文件 Diff 审阅抽屉与回合级检查点/回退（I16） |
| `--clarify-probe` | `ask_user` 结构化澄清卡（单选 / 多选 / 自定义输入） |
| `--copy-probe` | 按块复制与复制全部 |
| `--cull-probe` | 渲染命令分类 / 帧时 / 文本测量成本（`INSTRUMENT`） |
| `--delprov-probe` | 删除提供商：拒绝删除最后一个（需带提供商的 `--config`） |
| `--empty-probe` | 空状态引导（回放负对照 + firstRun 正对照） |
| `--enter-probe` | Enter 发送 / Shift+Enter 换行 |
| `--fold-probe` | 回合级折叠与展开往返行数不变（含不足两步负对照） |
| `--grow-probe` | Composer 多行自动长高、按钮并排不遮挡与封顶约束 |
| `--history-probe` | 历史磁盘会话回放至末尾与恢复态 |
| `--hit-probe` | REQ-04 边界：按钮禁用时点击不达 |
| `--hud-probe` | HUD 指针读写配对（防只读不建的死分支） |
| `--image-probe` | 多模态用户附图粘贴、像素封顶、缩略图渲染与协议回显 |
| `--import-probe` | 文件导入暂存、发送附相对路径、>10MB 与无工作区拒绝（5 相） |
| `--job-probe` | 后台作业卡片挂载、状态与尾部输出（v6，含负对照） |
| `--jump-probe` | 「跳到最新」按钮显隐状态机与点击回底（短夹具自述 `skipped-short-fixture`） |
| `--key-probe` | 全局快捷键 `Ctrl+B / I / , / N` 与 `Esc` 逐层退出 |
| `--mcp-probe` | MCP 启动状态副标、检视栏卡、失败 `system` 行与运行期 `t:"mcp"` 更新 |
| `--md-probe` | 富内容全套 41 相：块级（heading/fence/list/quote/hr）+ 行内粗体 · 斜体 · 删除线 · code · 链接 + 脚注 + 公式（解析 / 2D AST / 真实控件几何）（`blocks-session.jsonl`） |
| `--menu-probe` | 中栏 `↗` 导出与 `···` 内联菜单排位 |
| `--mode-probe` | 用户模式 vs 开发者模式切换、可逆性与检视栏记忆（5 相） |
| `--perm-probe` | 权限模式（v7）：cap 门控、`mode` 确认 → 控件文案、回放拒绝（5 相） |
| `--todo-probe` | 待办清单（`todo_write` T2）：上方浮动待办条显隐与进度、展开高度与三态符号、非法保留可见、重建稳定（4 相） |
| `--model-probe` | 模型切换浮窗（`Ctrl+M`）与 v4 上下文分母上屏 |
| `--orchestrator-probe` | 双模型编排器 cap、阶段切换与顶栏 `[规划]`/`[实施]` 前缀 |
| `--order-probe` | 块到达序可从模型完整恢复 |
| `--overlay-probe` | 注册式浮层拓扑、向下展开 / 右缘对齐、Rebuild 不叠套与 Light Dismiss |
| `--persist-probe` | 会话持久化与启动恢复 7 相验收（建议配 `--config <隔离路径>`） |
| `--plan-probe` | `propose_plan` 方案确认卡与批准后权限模式切换 |
| `--preview-probe` | P4 I：转录路径可点与只读预览面板（8 相） |
| `--proposal-probe` | ask 提案卡 unified diff / 作用域与无 detail 回落路径 |
| `--reasoning-probe` | 协议 v2 §7：思维链默认折叠与展开交互 |
| `--rebuild-probe` | 运行期整树重建前后行一致性与代数守卫负对照 |
| `--resize-probe` | 窗口缩放：root / scroll / 中栏 / caption 与版心同步 |
| `--select-probe` | 转录正文及工具折叠体选中复制（需配合 `--selectable-rows`） |
| `--session-probe` | 多会话创建、切换与冻结时钟 |
| `--settings-probe` | 设置面板、凭据注入与模型热切换（**强制要求 `--config <隔离路径>`**，否则 exit 2 拒启） |
| `--sidebar-probe` | 侧栏会话列表模型/视图一致与折叠 |
| `--state-probe` | 按钮使能、picker 状态、protocolVer 与缺 `model` cap 拒绝切换 |
| `--table-probe` | Markdown 表格渲染（6 相） |
| `--theme-probe` | 浅色 / 深色双主题令牌与切换 |
| `--valign-probe` | REQ-14：单行输入框垂直居中几何判据 |
| `--workspace-probe` | 工作区租约、真实目录列表与 `client_id` 气泡确认 |
| `--timer-probe` | 会话定时器（v7）：模型侧定时器与终态计数、`caps.timers` 门控与未知类型（`fixtures/timers/oneshot-timer.jsonl`） |
| `--close-guard-probe` | 关闭守卫 7 相：idle 放行 / 运行中任务 / 未触发定时器 / 等待确认 / 流式输出中 / `Esc` 取消 / 强制关闭 |
| `--mcp-mgr-probe` | MCP 管理页 7 相：页签切换 / 预置与保存 / 启停与删除 / JSON 导入（合法 + 非法）/ 全局作用域 / 校验拒绝 / 检视栏入口 |

**常用模式开关**：`--legacy-poll`（REQ-03 旧 8ms 轮询对照）、`--probe-contrast`（白底黑字探针模式）、`--row-mode autosize|listlayout`、`--scroll-sweep <px>`、`--selectable-rows`、`--agents`、`--backend gdi|gl`、`--theme dark|light`。

</details>

<details>
<summary>展开查看：38 份协议夹具（21 正向/基线 + 17 Hostile）与 4 个生成脚本</summary>

所有夹具位于 [`protocol/fixtures/`](protocol/fixtures/)。其中 `hostile` 夹具必须声明与其待测不变量匹配的协议版本，否则会被版本门豁免成空转：

| 夹具（相对 `protocol/`） | 类别 | 用途 |
|---|---|---|
| `fixtures/demo-session.jsonl` | 正向 | 完整标准会话（43 条消息） |
| `fixtures/realistic/realistic-session.jsonl` | 基线 | 真实编码会话（Markdown / 长日志 / 11 次 ask / 220 块 / 1213 条消息） |
| `fixtures/scale/scale-transcript-2000.jsonl` | 规模 | 2000 块 / 8906 条消息（建议 `--instant` 回放） |
| `fixtures/cot/cot-session.jsonl` | v2 | 长思维链流式 + 默认折叠 + `context` / `tokens` |
| `fixtures/subagent/parallel-two-agents.jsonl` | v5 | 两个 `task` 子代理并行、交错 `delta` |
| `fixtures/subagent/agent-cap-missing.jsonl` | v5 | 声明 `protocol:5` 但缺 `caps.agents` 门控对照 |
| `fixtures/proposal/write-edit-run-asks.jsonl` | v5/v6 | write/edit diff、run 作用域与 MCP 参数提案卡 |
| `fixtures/todo/todo-session.jsonl` | v7 | `todo_write` 三次整表覆盖（第三次 `status` 非法）+ 对应 `tool_result`：合并显示 / 标题进度 / 非法不顶掉（`--todo-probe` 基线） |
| `fixtures/permission/mode-switch.jsonl` | v7 | `hello.permission` + `mode` 成功/失败确认（I15 正向基线） |
| `fixtures/permission/mode-plan-auto.jsonl` | v7 | `hello.permission="plan"` + `mode ok:true mode:"auto"` + 未知档回 `ok:false`（I15 扩档基线） |
| `fixtures/hostile/mode-bad-ack.jsonl` | v7 Hostile | I15：`ok:true` 带未知档 / `ok` 非布尔 / `ok:false` 缺 `message` / id 重复 / 非 idle 成功 |
| `fixtures/mcp/status.jsonl` | v6 | `hello.mcp` 正常（含 HTTP）、失败与禁用服务状态 |
| `fixtures/jobs/background-task.jsonl` | v6 | `job start/output/end` + `job_output` / `job_kill` |
| `fixtures/markdown/blocks-session.jsonl` | 富内容 | heading / fence / list / quote / hr 混合顺序 |
| `fixtures/model-thinking.jsonl` | v6 | `model` 消息携带合法 `thinkingStyle` / `thinkingEffort` 字符串 |
| `fixtures/hostile/seq-gap.jsonl` | Hostile | **I4**：`seq` 缺口 + 未知 `t` + 悬空 `block_end` + 迟到 `delta` |
| `fixtures/hostile/truncated-final-line.jsonl` | Hostile | **§1.2**：最后一行 JSON 被 EOF 截断 |
| `fixtures/hostile/no-trailing-lf.jsonl` | Hostile | **§1.2**：末行缺 `\n` 结尾 |
| `fixtures/hostile/missing-client-id.jsonl` | Hostile | **I9 (v3)**：`kind:"user"` 缺 `client_id` |
| `fixtures/hostile/duplicate-client-id.jsonl` | Hostile | **I9 (v3)**：两个用户块复用同一 `client_id` |
| `fixtures/hostile/workspace-bad-ack.jsonl` | Hostile | **I10 (v3)**：`ok:false` 缺 `message` + 重复 `request_id` + 非布尔 `ok` |
| `fixtures/hostile/agent-undeclared.jsonl` | Hostile | **I12 (v5)**：块携带未 `start` 的 `agent` |
| `fixtures/hostile/agent-after-end.jsonl` | Hostile | **I12 (v5)**：`agent` `phase=end` 后仍有归属块 |
| `fixtures/hostile/parent-dangling.jsonl` | Hostile | **I13 (v5)**：`parent` 指向不存在的 `tool_call` |
| `fixtures/hostile/job-output-before-start.jsonl` | Hostile | **I14 (v6)**：`job` 的 `output` 出现在 `start` 之前 |
| `fixtures/checkpoint/checkpoint-session.jsonl` | v7 | 检查点创建与回退（`caps.checkpoints` / I16） |
| `fixtures/orchestrator/plan-execute-session.jsonl` | v7 | 双模型编排器阶段交接与退回重规划（`caps.orchestrator` / I17） |
| `fixtures/clarify/clarify-session.jsonl` | v7 | `ask_user` 结构化澄清卡（`kind:"clarify"`） |
| `fixtures/plan/plan-approve-session.jsonl` | v7 | `propose_plan` 方案确认与批准后模式切换（`kind:"plan"`） |
| `fixtures/vision/user-images-session.jsonl` | v7 | 多模态用户附图（`images` 相对路径与回显） |
| `fixtures/webfetch/webfetch-session.jsonl` | v7 | `web_fetch` 网页抓取工具调用 |
| `fixtures/hostile/checkpoint-bad-ack.jsonl` | v7 Hostile | I16：检查点回退非法确认（`running` 态成功 / `id` 重复 / `ok` 非布尔 / 缺 `message`） |
| `fixtures/hostile/mode-bad-plan-askid.jsonl` | v7 Hostile | I15：方案批准推送携带非法或复用 `askId` |
| `fixtures/hostile/user-images-too-many.jsonl` | v7 Hostile | I9：用户块 `images` 超过 4 张上限 |
| `fixtures/hostile/orchestrator-bad-phase.jsonl` | v7 Hostile | I17：`orchestrator` 非法 `phase`、空 `model` 与负 `handoffCount` |
| `fixtures/timers/oneshot-timer.jsonl` | v7 | `schedule_timer` 创建 → 到期 `fire`（`caps.timers`，`--timer-probe` 基线） |
| `fixtures/hostile/timer-fire-before-create.jsonl` | v7 Hostile | **I18**：`fire` 早于 `create` |
| `fixtures/hostile/model-thinking-nonstring.jsonl` | Hostile | `model` 思考配置字段为非字符串类型校验 |

确定性生成脚本：`gen_scale.py` · `gen_realistic.py` · `gen_cot.py` · `gen_blocks_fixture.py`。

</details>

<details>
<summary>展开查看：ECDI 能力需求账本摘要（REQ-01 ~ REQ-25，以账本 v5.29 为准）</summary>

完整证据链、受控对照读数与复核订正均见 [`docs/ecdi-capability-requests.md`](docs/ecdi-capability-requests.md)：

| 条目 | 主题 | 状态 |
|---|---|---|
| `REQ-01` ~ `REQ-04` | 短文本换行 / `tool_call` summary / `PostToUi` 异步投递 / 按钮使能 | ✅ **已闭合**（均已核实归属 harness 侧并修复，含 `PostToUi` 阻塞 `11599µs → 0` 实测） |
| `REQ-05` | GDI / GL `LineHeight` 不一致 | ✅ **已闭合**（ECDI Phase 31 修复） |
| `REQ-06` | 跨后端基线偏移 | ✅ **已裁决结案**（112 格复测记为已知现状） |
| `REQ-07` | （候选）折叠面板是否跳过隐藏子测量 | ❌ **复核否决**（ECDI Layout 已跳过，归属 harness 侧） |
| `REQ-08` ~ `REQ-17` | `DrawArc` / `Font::family` / `Font` 字重 / GDI `Color.a`（#71）/ 多行 `GetPreferredSize` / `Window::SetMinimumSize` / 单行 `verticalAlign` / 软折行 / hover 残留 / IME `WM_IME_CHAR` | ✅ **已闭合**（ECDI 对应 Phase / `#71` / `#86` 交付且 harness 侧已完成验证或收敛） |
| `REQ-18` | 光标卡死与 OS 鼠标捕获泄漏嫌疑 | ✅ **撤单闭合**（两阶段受控对照后归属反转 harness 侧，ECDI 零改动） |
| `REQ-19` | 应用侧无合规通路：**19-A** 光标形态值域 / **19-B** shell 打开文件 | **19-A ✅ 已闭合**（ECDI `#87`）；**19-B 🔄 开放**（记作能力缺口，`AppPreview` 暂用 `ShellExecuteW` 绕行） |
| `REQ-20` | 段内内联样式（styled spans） | ✅ **已闭合**（ECDI `#88` Phase 44/45 交付；本仓已消费粗体与行内 code） |
| `REQ-21` | `SpanStyle` 缺 `background`（行内 code 无底色块） | ✅ **已闭合**（ECDI `#90` Phase 48；本仓已透传底色） |
| `REQ-22` | `Widget::AutoSize` 浮点高度向零截断的亚像素裁切风险 | ✅ **已闭合**（ECDI `#93` 落地 `std::ceil` 取整策略） |
| `REQ-23` | GDI 链混合字体 `RunSlice` 未按基线对齐 | ✅ **已闭合**（ECDI `#91` 对齐 GDI 混排基线） |
| `REQ-24` | GDI 链 `Noto Sans SC` `tmHeight > LineHeight` 裁切字母下伸部 | ✅ **已闭合**（ECDI `#92` 引入 `TextMeasurer::Descent`） |
| `REQ-25` | `SpanStyle` 缺文本装饰与 span 交互命中（删除线 / 下划线 / 光标 / 点击） | ✅ **已闭合**（ECDI Phase 50；本仓已消费删除线与行内链接） |

</details>

---

## 当前状态与下一步

> 时点：**2026-12-16**。人向现状**只写本节**；机器向逐轮记录见 [`status.txt`](status.txt)。

### 已就绪

- **协议与验证**：JSONL `v7`（I1–I18）、38 份正负夹具、49 个 GUI 探针、`tools/regress.py` 全量门（含 `deadWidgetRefs` 活树不变量硬门）与 162 份 [`evals/`](evals/) 归档读数全部就位。
- **Agent Core**：多协议 LLM（`openai-chat` / `openai-responses` / `anthropic`）、**双模型规划-实施编排器**（Planner 只读规划 + Executor 实施 + `handoff_to_executor`/`request_replan` + 跨模型 thinking 清洗）、多提供商热切换、路径约束 + `ask`/`ask_user`/`propose_plan` 门 + Windows L1 沙盒、SSRF 防护 `web_fetch`、多模态 `read_image`、回合级检查点与回退、v5 子代理委派、v6 后台作业（含 GBK→UTF-8 转码与 timer/淘汰加固）、工作区两级记忆（`memory_*` 四工具 + `t:"memories"` 权威覆盖）、一次性会话定时器（`schedule_timer` / `timer_list` / `timer_cancel` + I18）、作业完整转录（`transcriptPath` + GUI 预览）、stdio/HTTP/SSE MCP Host（含 GUI 管理页与 `mcp_reload` 热重载）、三级上下文压缩、会话持久化及无凭据 `--provider=script` 全链路打通。
- **权限模式（协议 v7）**：`plan` / `ask` / `edit` / `auto` 四档已全部可用——`plan` 只读规划（裁表并硬拒写/命令/MCP）；`edit` 只放行工作区内非 `.git/` 写工具；`auto` 强绑 L1 沙盒 + 工作区 `cwd` + 破坏性/越界命令词法护栏（删除/破坏命令与 MCP 仍逐次确认）；输入卡提示行档位控件由 `caps.permission` 门控，点击弹出 4 档浮层，设置面板可配默认档（`config.json` v6），切换走 `mode` 请求 + 确认（I15），运行期只在 `idle` 生效（`propose_plan` 批准除外）。
- **桌面 GUI**：P1 / P1.5 / P4（A–K）落地（版心对齐单行浮卡 Composer、Design System v2.1 Slate+Indigo、代码块 `TextSpan` 语法高亮、多模态用户附图粘贴与缩略图、变更文件 Diff 审阅抽屉与检查点回退、顶栏模型/思考 chip、用户模式 ↔ 开发者模式分流、回合级折叠、Markdown 块级+内联+表格+脚注+2D 公式、文件导入暂存、`ask`/`clarify`/`plan` 卡片、子代理连续归属竖线、后台作业卡、MCP 状态面 + MCP 管理页、记忆卡 / 后台与定时卡（作业转录预览、定时器取消）、窗口与会话关闭守卫）；`TODO-06` / `TODO-07` 非拥有指针生命周期隐患、JSON 递归深度/代理对兜底、会话 ID 路径穿越防护与 `ChildSource::Stop()` 队列唤醒加固已全部通过验证。
- **预编译发布包**：`tools/make-dist.py` 可产出与校验 `dist/ecdi-harness-0.1.0-win64.zip`（含双 Core、GUI、样例夹具与许可证声明）。

### 尚未完成 / 下一步

| 事项 | 当前状态与说明 |
|---|---|
| **演示物料（截图 / GIF）** | 仓库内尚未入库实机截图，待补充到 README 与 GitHub Release 页面 |
| **GitHub Release 上传** | `v0.1.0` 打包与本地自检已就绪，上传对外发布由人工执行 |
| **真模型质量基线读数** | ✅ **首轮双协议基线已归档**：[`tools/agent-eval/`](tools/agent-eval/) 16 任务矩阵（`u2-flash`）：`openai-chat` **16/16 PASS**（`protocol_ok=16/16`）、`anthropic` **16/16 PASS**（`protocol_ok=16/16`），读数已归档至 [`evals/agent-eval-live-u2-flash-openai.json`](evals/agent-eval-live-u2-flash-openai.json) 与 [`evals/agent-eval-live-u2-flash-anthropic.json`](evals/agent-eval-live-u2-flash-anthropic.json)（并顺带发现及修复了子代理缺初始 `user` 消息导致 Anthropic 报 `400 Bad Request: messages is required` 的缺陷） |
| **后续功能与框架对齐** | MCP `notifications/progress` 进度往返与 GUI 进度面待做（OAuth 动态注册已拍板不做）；ECDI 侧仅剩 `REQ-19-B`（shell 打开文件）待框架排期，`REQ-21`~`REQ-25` 已全部闭合 |
| **权限模式后续档位** | ✅ **已补齐（2026-12-06）**：`plan`（只读裁表+硬拒）与 `auto`（L1 沙盒硬前置+工作区监禁+破坏性命令回 ask）已与 `PermissionPopup` 浮层一并落地 |
| **`evals/` 归档口径** | 最新归档为 2026-12-01（160 份）；12-02 / 12-04 两轮（REQ-21~25、公式渲染）只有账本 §6 的文字读数，未落 JSON —— 归档口径仍待拍板 |

> 命名说明：仓库名里的 `fake` 源于建仓初期。改名涉及克隆地址与外部链接变更，保持现状由维护者自行决定。

---

## 编码约定

两条规则独立，**不要混成一套**：

1. **行尾（LF）**：[`.gitattributes`](.gitattributes) 强制 `* text=auto eol=lf`，仓库内统一存 LF。唯一硬约束在 `*.jsonl`：必须**无 BOM + LF 结尾（含末行）**，由 [`protocol/validate.py`](protocol/validate.py) 强制拦截。
2. **BOM（保持与 `HEAD` 一致）**：当前 `HEAD` 438 个受控文件中 63 个带 UTF-8 BOM（包括 `README.md`、`status.txt`、`core/*.go`、`protocol/PROTOCOL.md` 等），与扩展名无关。`gui/CMakeLists.txt` 已启用 `/utf-8`，保留原有 BOM 分布仅用于维持逐字节回归基线可比性；[`tools/precommit-check.py`](tools/precommit-check.py) 会自动拦截相对 `HEAD` 的 BOM 漂移。

复现当前 `HEAD` 的 BOM 清单：

```bash
python - <<'PY'
import subprocess
files = [f for f in subprocess.run(['git', 'ls-files'], capture_output=True, text=True
                                  ).stdout.split('\n') if f]
bom = [f for f in files
       if subprocess.run(['git', 'cat-file', 'blob', 'HEAD:' + f],
                         capture_output=True).stdout.startswith(b'\xef\xbb\xbf')]
print('%d/%d files carry a BOM' % (len(bom), len(files)))
for f in bom:
    print('  ', f)
PY
```

---

## 许可证

[MIT](LICENSE) © 2026 momoya-zh · 二进制分发第三方声明见 [`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md)
