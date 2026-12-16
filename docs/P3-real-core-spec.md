# ECDI_fake_harness · P3 实施规格：真 agent core（真模型 + 真工具）

> **定位**：P1 的 GUI 吃夹具，P1.5 接上假 core 走真管道——两者都还不是「能干活的 agent」。
> P3 = 协议与 GUI 两侧已就绪的契约，第一次接上**真模型 + 真工具执行**。
> ★ P3 **是主线而非可选收尾**——本项目要的是「一个能真用的 agent GUI」，
> 见 [`positioning.md`](positioning.md) §2 / §6；假 core **原样保留**为回归仪器（§1.2）。
> 状态：**v1.5 已实施**（2026-12-01；v1.4 = P3.6 多提供商模型热切换；v1.5 = §4.1.1
> 无凭据 `--provider=script`：同一 agent loop 下的确定性真工具/ask/job 演示）。

---

## §0 已拍板的决策（2026-10-24，用户三连拍板）

| # | 决策 | 内容 |
|---|---|---|
| D1 | **模型接入** | **OpenAI 兼容端点**：`--base-url` / `--model` / `--key` 三参数可配，不绑定任何厂商（GLM / OpenAI / DeepSeek / 本地网关都能接）。规格不写死厂商；先用哪家跑通由启动参数决定 |
| D2 | **工具集** | **第一批（只读）**：`read_file` / `list_dir` / `grep`。**第二批（2026-11-04 已上线）**：`write_file` / `edit_file` / `run_command`，三件默认过 ask 门（见 §4.4.1）。**第三批（协议 v5，`--agents` 开关）**：`task` 委派子代理，只给根代理（见 §4.4.2） |
| D3 | **形态** | **同仓 `core/` 扩展**：新目录 `core/cmd/ecdi-core/`（Go），与 fake-core 共用 go module；公共帧层下沉 `core/internal/wire/`（§3），fake-core 行为**逐位不变**（验收 A2 把门） |

---

## §1 范围

### 1.1 做

| # | 内容 |
|---|---|
| 1 | **真 core `ecdi-core`**（`core/cmd/ecdi-core/`，Go，**零第三方依赖**）：stdin/stdout JSONL 双向（协议 v3）、stderr 日志、状态机形状与假 core 同源 |
| 2 | **OpenAI 兼容客户端**（`llm.go`）：`POST {base-url}/chat/completions`，`stream:true` SSE；标准库 `net/http` + `encoding/json`，**不引入 SDK**。增量聚合 `tool_calls`（按 `index` 拼 `name` / `arguments` 分片）与 `reasoning_content` |
| 3 | **agent loop**（`session.go`）：`prompt` → LLM 流式回复（文本/思维链 delta）→ `tool_calls` → 执行只读工具 → `tool` role 消息回模型 → 续推 → 轮结束发 `usage` → `idle` |
| 4 | **只读四件真执行**（`tools.go`）：`read_file`（文本，上限见 §4.4）/ `list_dir`（单层）/ `find_files`（glob 递归查找，2026-11 增补）/ `grep`（正则，工作区内递归，上限命中数）。路径以 **workspace 为根**解析 |
| 4b | **写入/执行三件**（2026-11-04，§4.4.1）：`write_file` / `edit_file` / `run_command`。有了这三件，agent 才算「能改代码、能跑验证」，而不是只能看。全部逐次过 ask 门（不进 `--allow-tools` 默认值） |
| 4c | **`task` 委派**（协议 v5，2026-11-04，§4.4.2）：根代理可把只读探查派给 1–N 个子代理并行做，各自独立上下文、只回一段结论。**委派即授权**：一次 ask 覆盖子代理的全部只读工具面。默认**关**（`--agents`） |
| 5 | **ask 门首次在真实路径承重**：真实工具调用默认先过 `ask`（§4.3）；**2026-11-02 起只读四件默认免 ask**（`--allow-tools` 默认值 = `read_file,list_dir,find_files,grep`，运行者可整体改写，空值 = 恢复全 ask）；写/执行工具不进名单 |
| 6 | **workspace 真消费**：`hello.caps = ["tools","ask","workspace"]`；收到 `workspace` 请求 → 校验目录存在 → `os.Chdir` → 按协议 §3.9 规范化回显。GUI 侧工作区功能自此有真实对端 |
| 7 | **真值纪律**：`usage` 的 `turn/input/output` 全部取 API 返回的真值；`hello.context` 默认**不发**（分母未知 ⇒ GUI 显示 `—`），可 `--context N` 显式声明；`block_end.tokens` **不发**（流式 per-block token 不可得，估算 = 编造读数，协议 §3.5 明令禁止） |
| 8 | **无凭据 script provider**（2026-12-01，§4.1.1）：`--provider=script` 用确定性本地剧本替换模型来源，但真工具执行、ask、job、history、resume 全部复用 `session.chatLoop`；不是 GUI 回放，也不伪造工具结果或 usage |

### 1.2 不做（显式排除）

| 内容 | 理由 |
|---|---|
| 写工具 / shell 执行 | 第二批。2026-11-05 起 `run_command` 走**内置 L1 沙盒**（Job Object + 受限令牌，fail-closed；非 Windows 退守进程组）。L2 物理隔离仍由运行者保证（`positioning.md` §4.3） |
| MCP host | P4。README「下一步」：没有 core，host 没有可授予的对象 |
| 多会话 / resume / 重连 | 协议 `session` 字段已留，实现推后 |
| 自动重试 | 网络断 / API 错 → `error(fatal:false)` 显式可见，重试由用户重新 `prompt`。静默重试会把「网络慢」伪装成「模型停顿」，污染读数。（★ 2026-11-30 修订：改为**显式可见的自动重连**——最多重试 5 次，逐步退避 1/2/4/8/16/24s，流内 60s 无数据判超时；每次重连发 `system` 块明示进度，中途断流先以 `ok:false` 收尾残块并丢弃再重发，耗尽后仍发 `error(fatal:false)`） |
| 长会话上下文管理（截断/摘要） | 第一版 messages 全量携带；成本与规模问题登记观察（§7） |
| **任何对 ECDI 框架 / GUI 的修改** | 铁律。GUI 侧协议实现已全就绪（§2 B2），预期**零改动**；实施撞墙才登记 REQ |
| **真 core 读数混入回归基线** | `positioning.md` §1.2：`ReplaySource` 的读数是契约，真 core 的读数**天然浮动**（网络、模型、调度）——两者**不得**进同一份基线（验收 A8 落盘时显式标注） |

---

## §2 基线事实（2026-10-24 核对）

| # | 事实 | 影响 |
|---|---|---|
| B1 | `MessageSource` 接口（`Next`/`Send`/`IsLive`）与 `ChildSource::Start(exePath, args)` 均就位；args **原样作为命令行**传 `CreateProcessW`（`ChildSource.cpp:95`）——多 flag 透传、值可带引号 | 真 core 无需 GUI 侧任何配合；`--core core/bin/ecdi-core.exe --core-args "--base-url=… --model=… --key=…"` 直接可用 |
| B2 | 协议 v3 全部相关契约 GUI 侧已实现并验证：`prompt.client_id` 回显（§4 + I9）、`ask`/I3、`error.client_id`（§3.8）、`workspace` I10、`hello.caps` 驱动 UI（§3.1） | 真 core 是这些契约的第一个**非假 core**消费者；**协议不改**——这是 P1 冻结契约的第二次真实兑现 |
| B3 | 假 core 已有 workspace 租约模式可参照：未决期间拒绝 `prompt` 与第二个 `workspace`（`core/session.go:108`） | 真 core 的交错拒绝规则直接同构复制 |
| B4 | `state` 驱动使能、`waiting → answer` 全链、`usage`/上下文百分比渲染均已在假 core 上验证 | 真 core 只需把 `state`/`ask`/`usage` 发对，渲染侧零风险 |
| B5 | `go1.25.5 windows/amd64` 在 PATH；SSE 是纯文本协议，标准库足够 | 零第三方依赖原则可维持（B1 同上） |
| B6 | 假 core 的 `hello` 在进程启动即发、`context` 字段可选、`caps` 驱动 GUI 交互可见性 | 真 core 同形；`context` 按 D1 纪律处理（§1.1 条 7） |
| B7 | 协议 §3.5：`tokens` 可选，**禁止用字符数冒充**；§3.1：分母未知必须显示 `—`，**不得猜测或按 0 处理** | 真 core 的「真值纪律」不是风格偏好，是协议明文（§1.1 条 7） |

---

## §3 文件清单

| 文件 | 职责 |
|---|---|
| `core/internal/wire/` | **公共帧层**（从假 core 下沉，唯一真相源）：JSONL 帧读写、信封（`t`/`seq`/`ts`）、seq 分配器、stderr 日志器（含**密钥遮蔽**）、协议常量（消息类型 / caps / 状态名）。★ 下沉后假 core 改为引用，行为逐位不变（A2 把门） |
| `core/cmd/ecdi-core/main.go` | 真 core 入口：flags（§4.1）、stdin 行读循环、`bye`/EOF 收尾 |
| `core/cmd/ecdi-core/session.go` | agent loop + 状态机（idle/running/waiting/cancelled/error，与协议 §6 同形；I3 自守：`ask` 后、`answer` 前不发任何消息） |
| `core/cmd/ecdi-core/llm.go` | `llmStreamer` 契约与工厂；OpenAI 兼容客户端：SSE 解析、delta 聚合（文本 / `reasoning_content` / `tool_calls` 按 index）、usage 提取、http 请求级 cancel（§4.6） |
| `core/cmd/ecdi-core/script_llm.go` | 无凭据确定性剧本：只实现模型流，工具仍由真 session 执行；`demo` / `job` 两个内置场景，`usage=nil` |
| `core/cmd/ecdi-core/script_llm_test.go` | script 单测 + session E2E：真文件 allow/deny、取消、真实 job、MCP 默认关闭 |
| `tools/script-smoke/drive.py` | 真二进制无 key 冒烟：启动校验、协议 seq/block/job 不变量、真工具与 ask；接在 `regress.py` §2f-b |
| `core/cmd/ecdi-core/tools.go` | 只读四件 + 写入/执行三件（2026-11-04）+ 作业控制三件（2026-11-05，只给根代理）：参数校验（workspace 根解析 + 越界拒绝）、执行、结果截断（§4.4 / §4.4.1）；子进程创建标志在 `proc_windows.go` |
| `core/cmd/ecdi-core/memory_tools.go` | 工作区记忆四工具（2026-12-14）：`memory_search` / `memory_read` / `memory_save` / `memory_delete`；只读两件免 ask，写两件过 ask，`detail.diff` 预览（§4.4.4） |
| `core/cmd/ecdi-core/timers.go` | 一次性会话定时器（2026-12-16）：`schedule_timer` / `timer_list` / `timer_cancel`，1–86400s / 并发 ≤8 / 仅会话内存 / 只在 idle 注入 prompt（§4.4.5） |
| `core/go.mod` | 不变（module `ecdi-fake-core`；改名推后，避免一次实施两个动作） |
| `core/bin/ecdi-core.exe` | 构建产物（`go build -o bin/ecdi-core.exe ./cmd/ecdi-core`；`/core/bin/` 已 gitignore） |
| **gui/ 侧** | **预期零改动**（B2）。若有缺口 → 登记需求，不在本阶段顺手改 |

---

## §4 行为规格

### 4.1 flags

```
--provider string    模型来源驱动：openai（默认）/ script（无凭据确定性演示）
--script string       script 剧本：demo（目录 + 写入 ask）/ job（真实后台作业）；默认 demo
--base-url string    OpenAI 兼容端点根（如 https://open.bigmodel.cn/api/paas/v4）；openai 驱动必填
--model string       模型名（如 glm-4.6）；openai 驱动必填，script 默认 script-demo / script-job
--key string         API 密钥；缺省读环境变量 ECDI_CORE_KEY；openai 驱动两者皆空 → 启动即退出（stderr 说明）
--context int        上下文窗口容量（token）；0 = 不发 hello.context（GUI 显示 —）
--allow-tools string 逗号分隔的免 ask 工具名单；默认 "read_file,list_dir,find_files,grep"（只读四件）；`--allow-tools=` 空值 = 全部 ask
--permission-mode string 初始权限模式：ask（默认，逐次确认）/ edit（写文件自动放行，.git/ 除外）；未知值启动即退出（§4.3.2）
--allow-readonly-commands bool
                     自动放行**只读命令**（默认关）；v1 仅 git status / rev-parse / ls-files / log，其余命令仍 ask（§4.3.1）
--workspace string   初始工作区；缺省 = 进程 cwd（与假 core 同形，stderr 记 initial workspace）
--quiet              关闭 stderr 日志
```

★ **密钥卫生**：密钥**绝不**进入 stderr 日志、摘要、转录或 `bye.reason`（日志器在 wire 层统一遮蔽）；`--key` 出现在进程命令行属可接受的第一版形态（本机单用户场景），环境变量是推荐路径（A9 把门）。

### 4.1.1 script provider（2026-12-01）

```cmd
core\bin\ecdi-core.exe --provider=script --workspace=.
core\bin\ecdi-core.exe --provider=script --script=job --workspace=.
```

- `--provider=script` 时不要求 `--base-url` / `--model` / `--key`，模型名回落为 `script-demo` 或 `script-job`；
  默认 `--provider=openai` 的必填校验与 HTTP 行为不变。
- 剧本只实现 `llmStreamer.Stream`：根据最后一条 user 之后的消息决定下一步，返回真工具调用或最终文本。
  它不执行工具、不生成伪结果、不持有第二份会话状态，因此多轮与 resume 仍由真 core 历史决定。
- `demo`：`list_dir` → `write_file(.ecdi/script-demo.txt)` → 最终回答；写入必须过 ask，deny 后文件不得出现。
- `job`：`run_command(background=true)` → 从真实启动结果取得 job id → 两次 `job_output` → `job_list` → 最终回答。
- `tools == nil` 的摘要/收敛请求只返回文本，绝不发工具调用；script 不产生 `usage`，继续遵守 D1 真值纪律。
- script 且未显式传 `--mcp-config` 时关闭 MCP 自动发现；切工作区也不自动拉起第三方 server，保证离线演示无外部副作用。
- 显式 `--mcp-config` 仍走现有 MCP 链；该组合不是默认演示验收面。

### 4.2 一轮对话的消息流（协议 v3 全契约）

```
prompt(text, client_id)
  → state running
  → block_start kind:user（回显同一 client_id，I9）… block_end
  → [LLM 流式]
      reasoning_content 分片 → block_start kind:reasoning + delta … block_end（不发 tokens）
      content 分片           → block_start kind:assistant + delta … block_end
      tool_calls 聚合完成    → block_start kind:tool_call(id, name, args)
                               → ask（§4.3）→ 执行
                               → tool_result(for=id, ok, text)
                               → block_end(ok)
                               → tool role 消息回 LLM → 续推
  → usage(turn/input/output，API 真值)
  → state idle
```

- ★ **`tool_call` 的 `block_start` 在发起执行前发**：GUI 的「等待结果」卡于是有真实的时间窗（假 core 里它是瞬时伪造的）——这正是 positioning §2.1 要的真负载。
- ★ **流式文本按 API 分片逐条 `delta`**：不做服务端聚合再发——「真时序、真突发」是 P3 的评估目的（REQ-03 的 `PostToUi` 推路径自此有真实突发可压）。
- `reasoning_content` 缺失（模型不产思维链）→ 不发 reasoning 块，无协议影响。

### 4.3 ask 门（真实路径首次承重）

- 每个工具调用执行前发 `ask {kind:"permission", question:"<name> <参数摘要>", options:[allow/deny], default:"deny"}` → `state=waiting` → **阻塞等 `answer`**（I3 自守）。
- `deny` ⇒ **不执行**；回模型的消息为工具结果「用户拒绝了该操作」（模型可据此调整），GUI 侧 `tool_result(ok:false, summary:"用户拒绝")`。
- ★ 豁免只经 `--allow-tools`（运行者的**配置**）——harness/core 不做任何「这个该不该问」的启发式（`positioning.md` §5.2 配套纪律：只做配置 + 展示 + 转发，不做策略）。
- ★ **2026-11-02 修订**：`--allow-tools` 默认值由空改为 `read_file,list_dir,grep`。修订理由是"边界可证明"而不是"信任模型"：三件全只读，且 `resolveInWorkspace` 按**解析后的真实路径**判边界（`..` 逃逸、根外绝对路径、工作区内符号链接/junction 指向外部，全部拒绝；`grep` 遍历对每个重解析点再判一次）。逐次确认不增加保护，只剩摩擦。**`--allow-tools=`（显式空）恢复全 ask**；这是 flag 默认值，不是运行时启发式——core 仍然不看路径去猜"该不该问"。
- ★ 只读 ≠ 无害，但无危害的边界变了：`read_file` 读得到的是**工作区内**一切可读文件（别的项目的密钥只在你把它复制/链接进来时才有风险，而链接那条已被 `realPathWithin` 堵上）。写工具（write / shell / 网络）**必须留在 ask 门内侧**，不得进入默认名单。
- ★★ **2026-11-05 增补：ask 的 `detail` 提案卡（协议 v5 §3.6 可选字段）**。写工具上线后暴露的洞：问句是**截断的纯文本**（`edit_file` 新旧串各 60 字符、`run_command` 160 字符），用户审不了他在允许什么——而这道门是提示注入场景下的最后一道人工防线。增补内容：
  - **core 义务**：`ask` 增可选 `detail`——write/edit 带 `diff`（**unified diff，旧侧 = 批准前的磁盘内容**，`core/cmd/ecdi-core/diff.go`；新文件 = `--- /dev/null` 全 `+` 行；edit = 替换片段的 diff）、run/task 带结构化作用域字段（完整命令不截断 / cwd / 超时 / 任务与预算）。读不了的文件**不带 diff**（回落问句），不编假数据。
  - **GUI 义务**：`detail` 在场 ⇒ 折叠体**默认展开**渲染提案（mono 一行一控件不折行、`+`ok/`-`err 配色）；缺失/非对象/`tool` 未知 ⇒ 回落问句文本（= v4 行为逐位）。渲染规格见 `PROTOCOL.md` §7「ask 提案卡」。
  - **不做成不变量**：detail 是渲染数据（与 `args` 同地位），损坏的最坏后果是回落问句——不造恒难触发的机器检查。机读证据走 `--proposal-probe`（模型侧重切行 ⇔ 视图侧建行统计两路对齐 + 无 detail 夹具的负对照）。

### 4.3.1 只读命令自动放行（`--allow-readonly-commands`，2026-12-05）

**要解决的问题**：工具面已有 `list_dir` / `read_file` / `grep`，缺的只有「看仓库状态」——
`git status` / `log` / `ls-files` / `rev-parse` 是纯读取，却每次都要人点一次允许，长任务里摩擦极大。

**它是什么 / 不是什么**

- 它是**便利过滤**（跳过一次人工确认），**不是安全边界**——与 ask 门同一句话（PROTOCOL §3.6）。
  真正的边界仍是 `resolveInWorkspace` + L1 沙箱；本开关不改这两者任何一行，也不跳过沙箱。
- 它**不防**运行者自己 git 配置里的 helper（`diff.external` / `core.fsmonitor` 等）：
  那些属于「用户自己的配置」，本层不做承诺，也不假装做了。

**判据（正匹配 + fail-closed）**：实现在 `core/cmd/ecdi-core/readonly.go`，纯函数
`classifyReadOnlyCommand(cmd) (bool, reason)`，只有**整条命令**命中才放行：

1. 先拒 shell 元字符与引用字符：`; | & < > ( ) $ % ^ ` ! { } [ ] * ? ~ " '` 与换行；
2. 空白切词；程序名必须匹配 `^[A-Za-z][A-Za-z0-9_.-]*$`（含 `\` `/` 的路径形态一律拒）；
3. 程序白名单 **只有 `git`**，子命令白名单 **只有** `status` / `rev-parse` / `ls-files` / `log`；
4. 子命令级禁区：参数以 `-p` / `--patch` / `--output` / `--ext-diff` / `--textconv` /
   `--no-index` / `--paginate` 等开头 ⇒ 拒绝（全局选项在语法上到不了这里，列出只为纵深防御）；
5. 其余一切形态（含空命令、只有程序名、解析失败）⇒ **回到 ask**。

**v1 明确不放**：`git diff` / `show`（外部 diff 配置可拉起程序）、`dir` / `type` / `where`
（三方言语义不同，且 `list_dir` / `read_file` 已覆盖）、`go` / `python` / `npm`（写盘）。

**与 `--allow-tools` 的关系**：名单是「按工具名全放」，本开关是「按命令内容放」，两者并存；
显式 `--allow-tools=run_command` 仍然全放（精确配置优先于内置判定）。

**判据与证据**：`readonly_test.go`——正负成对表（每条放行形态配一条「长得像但不只读」的负例）、
元断言（白名单外程序零放行）、单变量 A/B（只改 `autoReadOnlyCmds`：开 ⇒ `git status` 0 次 ask，
关 ⇒ 同命令 1 次 ask），外加会话级 E2E（放行后 `tool_call → tool_result` 链仍完整）。

### 4.3.2 权限模式（协议 v7 §3.15，2026-12-05 / 12-06 扩档）

**四档**：`plan`（只读规划）/ `ask`（默认，= v6 行为）/ `edit`（`write_file` / `edit_file` 自动放行）/ `auto`（写+常规命令自动放行）。
`--allow-tools` 与只读命令白名单（§4.3.1）独立生效，互不替代（`plan` 档除外：硬件裁表并拦截写/命令/MCP）。

- **`plan` 档**：`toolDefs()` 裁剪掉 `write_file` / `edit_file` / `run_command` 与全部 `mcp__*`（保留只读四件、`todo_write`、`task` 及作业控制工具）；`runToolCall` 在 `skipAskReason`/`askQuestion` 之前双重硬拒（不弹 ask、不执行、`summary = "规划模式拦截"`），即便配置了 `--allow-tools` 或 `--allow-readonly-commands` 亦同。
- **`auto` 档（L1 沙盒硬前置 + 破坏性命令词法护栏）**：
  - 要求 `getSandboxConfig().Enabled && getSandboxProbeErr() == nil`；启动期 `--permission-mode=auto` 不满足即 exit 2，运行期 `mode` 切入不满足回 `ok:false` 并保留原档；
  - `write_file` / `edit_file` 同 `edit` 档（工作区内且非 `.git/`）；
  - `run_command` 须同时满足「L1 就绪 + 工作区 `cwd` + `!isDestructiveCommand(cmd)`」才自动放行，否则回到 ask 门（删文件/清盘/`git clean/reset/push`、越界路径引用、`.git/` 与嵌套壳混淆均回 ask；词法护栏属合作性防线，真实 OS 隔离由 L1 沙盒承担）；
  - MCP 工具**永远不**因 `auto` 自动放行。

**`.git/` 例外**（硬编码）：目标路径解析失败或含 `.git` 段（逻辑路径 + 真实路径双重判定，并归一 Windows 尾点/尾空格）⇒ 回到 ask。理由：
hooks / config 可被写成可执行代码，不属于「改源码」授权覆盖的范围。

**运行期切换**：gui→core `mode` 请求仅 `idle` 合法（GUI 排队），core 无论成败
都回 `mode` 确认：成功回已采用档、失败回**当前仍在生效**的档（I15）。
未知档位值或前置条件不满足 ⇒ `ok:false` + message，**不断流、不拒连**（未来加档不炸旧 GUI）。

**启动期**：`--permission-mode` 未知值（或 `auto` 时 L1 沙盒不可用）在 `newSession` 之前启动即退出（exit 2），不静默回落 ask，且 `hello.permission` 严格反映真实初始档位。

**判据**：`permission_test.go`（路径保护表 / `isDestructiveCommand` 正负表 / `plan` 裁表与运行期硬拒 / `auto` L1 门控与破坏命令回 ask / `handleModeSwitch` 成功与失败 / E2E 写盘两臂）；GUI 侧 `--perm-probe` 守 cap 门控、4 档文案与 `PermissionPopup` 生命周期。

### 4.4 工具规格（只读四件）

| 工具 | 参数 | 行为 | 限制 |
|---|---|---|---|
| `read_file` | `path` | 读文本（UTF-8；含 BOM 原样保留） | 相对路径以 workspace 为根；**越界拒绝**（解析后不在 workspace 内 → 工具报错，不执行；★ 按**真实路径**判，工作区内指向外部的符号链接/junction 同样拒绝）；上限 40 KB，超出截断并在结果尾部标注「（截断，共 N 字节）」 |
| `list_dir` | `path`（缺省 `.`） | 单层目录：目录在前带 `/` 尾、文件在后，按名排序 | 同越界拒绝；单层不递归（GUI 侧栏语义一致） |
| `find_files` | `path`、`pattern`（可选 glob，支持 `**`） | 递归列出文件（跳过 `.git`），输出 workspace 相对路径（`/` 分隔），排序 | 同越界拒绝；命中上限 500 条 + 截断标注；不读内容（因此没有大小/二进制限制） |
| `grep` | `pattern`, `path`（缺省 `.`） | Go 正则，workspace 内递归文本文件，输出 `相对路径:行号: 行内容` | 命中上限 200 行 + 截断标注；跳过二进制（NUL 探测）与超大文件（>1 MB） |

★ **GUI 渲染与模型输入用同一份结果文本**（同一截断）——两份文本会出现「GUI 看到的和模型拿到的不一样」，那是一个新的不可判定面。

#### 4.4.1 写入 / 执行三件（2026-11-04 新增，D2 的第二批）

**动机（定位调整）**：只读工具面 ⇒ agent 只能看不能改 ⇒ 这个 GUI 永远停在演示态。三件上线的直接目的是让「人能拿它干活」成立，**不是**为了给 ECDI 采数据。

| 工具 | 参数 | 行为 | 限制 |
|---|---|---|---|
| `write_file` | `path`, `content` | 整文件写入（新建或覆盖）；父目录不存在则 `MkdirAll` | 上限 2 MB；`content` **缺参数 ≠ 空内容**（缺 ⇒ 报错，防"漏传即清空"）；越界拒绝 |
| `edit_file` | `path`, `old_string`, `new_string`, `replace_all?` | 逐字节精确替换；回执带「替换几处 / 首次在第几行」 | `old_string` 为空 ⇒ 拒绝；匹配不唯一 ⇒ 拒绝（除非 `replace_all:true`）；文件上限 1 MB；越界拒绝 |
| `run_command` | `command`, `timeout_seconds?` | 工作区根下执行（Windows `cmd /c`，其他 `/bin/sh -c`），合并 stdout+stderr | 超时默认 60 s / 上限 300 s；输出上限 24 KB（**保留头尾各半** + 显式省略标注）；子进程环境**剔除 `ECDI_*_KEY`** |

- ★ **三件都**不在 `--allow-tools` 默认值里 ⇒ 逐次过 ask 门。要豁免由运行者显式写，不设默认。
- ★ ask 问句按工具定制（`tools.go: askPrompt`）：写文件报「路径 + 字节/行数」，改文件报「旧→新摘要」，跑命令报**命令行原文**（截 160 字符）。问句保持**单行**——GUI 的 ask 行有折叠摘要（`UiCommon.cpp AskSummary`），多行会先被压扁。
- ★ 子进程**不给控制台**：GUI 用 `CREATE_NO_WINDOW` 拉起 core，`cmd.exe` 再从无控制台父进程启动会**新建**一个黑框窗口 ⇒ `proc_windows.go` 显式 `CREATE_NO_WINDOW + HideWindow`。
- ★ **已知局限（不掩盖）**：`exec.CommandContext` 到超时只杀直接子进程，孙进程可能留下；根治要作业对象（`CreateJobObject` + `KILL_ON_JOB_CLOSE`），未做。
- 验收：`go test ./cmd/ecdi-core` 内 `TestWriteFile_*` / `TestEditFile_*` / `TestRunCommand_*` / `TestAskPrompt_*` / `TestToolDefs_SixToolsWithSchemas`（缺参、越界、不唯一、非 0 退出码、cwd、密钥剔除、问句单行、截断字符边界）。
- ★★ **真链路人工验收（2026-11-04 20:17，DeepSeek 会话 `s-20261104-121617-284b`）**：用户让模型「往 Hello.txt 里写你好」，全程无人工干预地走完
  `list_dir`（免 ask）→ `read_file Hello.txt`（免 ask，读到空文件）→ `write_file {"path":"Hello.txt","content":"你好"}` →
  **ask 门问句 = 「允许写入 Hello.txt 吗？（整文件覆盖，6 字节 / 1 行）」**（正是 `askPrompt` 的定制形态，含路径与字节/行数）→ 用户允许 →
  `tool_result` = **「已覆盖 Hello.txt（6 字节，1 行）」** → 模型再自己 `read_file` 复核 → 「已完成」。
  落盘实测：`Hello.txt` = `e4 bd a0 e5 a5 bd`（6 字节，「你好」，无尾随换行，20:17:21）。
  ⇒ 这条覆盖了三件里最难的一条（真模型 · 真 ask 交互 · 真写盘 · 结果回模型），比单测更硬。

#### 4.4.2 `task` 子代理（协议 v5，2026-11-04；`--agents` 开关）

**动机**：一次「找出这三处渲染入口」的调查会烧掉主上下文一半的窗口，而主代理其实只需要一句结论。

| 项 | 内容 |
|---|---|
| 工具 | `task`，参数 `task`（必填，自足的任务描述）+ `name?`（显示名，缺省取任务首句） |
| 出现在谁的桌上 | **只有根代理**，且只有 `--agents` 开启时。子代理拿到的工具表里没有 `task`（`toolDefsFor(false, 1)`）——深度 1 靠「看不见」实现，运行时的 `isReadOnlyTool` 兜底 |
| 授权模型 | **委派即授权**：一次 ask 覆盖子代理的全部只读工具（`read_file`/`list_dir`/`find_files`/`grep`，工作区边界完全继承，不提升任何权限）。子代理内部**不再逐次询问**；★ 2026-11-21 起工具表也只发这四件（此前表里多带写/执行三件，与授权文案互相打脸） |
| ask 问句 | `delegationAskPrompt`：必须列明**任务原文 + 授权工具集 + 轮数/时间预算**，单行。没写清「授权了什么」的确认框等于没确认 |
| ★ `task` 永不豁免 | 即便运行者把 `task` 写进 `--allow-tools`，它仍过 ask 门——这一问**就是**授权本身 |
| 并发 | 同一条 assistant 消息里的多个 `task` 并行，受 `--max-agents`（默认 2，上限 8）信号量约束 |
| I3 的保法 | 全部 ask 在**任何子代理启动之前**完成（相序），不是靠给 `Emit` 加静默门。理由：写锁方案会让用户的思考时间 = 整条转录冻结，且死锁面更大 |
| 预算 | `--agent-max-turns`（默认 8）、`--agent-timeout`（默认 120 s）；`turnCtx` 派生 ⇒ 用户按停止，子代理一起停（各自 `agent end ok:false` 收尾，不悬空） |
| 上下文隔离 | 子代理自己的 `history`，不写主 `ctxWriter`、不参与主代理压缩；主历史只落一条 `tool` 消息 = 结论摘要 |
| 用量 | 子代理的 input/output **只出现在 `agent.phase=end`**，不进 `usage`（否则上下文百分比会把子代理的账算进去） |
| 节流 | 每路一个 `deltaCoalescer`（≥1 KB 或 60 ms 一次）；`block_end` 前强制 flush。**只对子代理合批**——根代理的 delta 粒度是既有探针的读数基线 |

- ★ `wire.Out` 因此**必须**加锁（v5 前是单写者假设）：两路 goroutine 同时进 `Emit` 会「读 seq → 自增 → 写行」三步交错，I4 直接破。
- ★ 块号改 `atomic.Int64`，但**仍只有一个计数器**（不按代理前缀分空间）：id 只要流内唯一即可，归属由 `agent` 字段表达；分空间会让根代理的 id 也变，而「`--agents` 关闭时逐字节不变」是回归基线的前提。
- 验收：`go test ./cmd/ecdi-core` 内 `TestAgent_DelegateSuccess` / `TestAgent_ParallelTwoAgentsOverlap`（靠服务端 hold 卡住两路，断言"都在飞时没有任何 `agent end`"）/ `TestAgent_CancelPropagates` / `TestAgent_DepthLimit` / `TestAgent_ContextIsolation` / `TestDeltaCoalescer_Concatenation`；`go test -race` 全绿（并发判据不是靠读代码确信的）。

#### 4.4.3 `todo_write` 待办清单（2026-12-05，**协议零改动**）

**动机**：多步任务里用户只能看到「正在改」，看不到「还剩几步」。回合折叠把过程行收进
摘要条之后，这个问题更明显——事后连「它原本打算分几步」都读不到。

| 项 | 内容 |
|---|---|
| 工具 | `todo_write{todos:[{content, status}]}`，**整表覆盖**（不是增量）。`status ∈ {pending, in_progress, completed}`；上限 50 项；显式 `[]` = 清空 |
| 出现在谁的桌上 | **只有根代理**（`toolDefsFor` 的 `depth == 0` 块）。子代理的任务是一次只读探查，不该立第二份互不相干的清单 |
| 授权模型 | **免 ask**，且**不进** `--allow-tools` 默认名单：它不写盘、不执行、不扩大授权面（与 `job_*` 同族；「按工具名豁免」与「本来就不需要授权」是两件事，后者不该靠前者表达） |
| core 状态 | **零状态**。清单的唯一真相 = 转录里**最后一条合法** `todo_write` 的 `args`。core 存副本会在切会话/重启/回放时出现两份真相 |
| fail-closed | 缺字段 / `todos` 为 `null` / 非数组 / 单项非对象 / `content` 空 / 未知 `status` / 超 50 项 ⇒ 整批拒绝，`tool_result ok:false` + 中文原因。**不做「跳过坏项保留好项」**——半份清单比没有更误导 |
| `null` ≠ `[]` | `null` 与「字段缺失」都算错误，只有显式 `[]` 才是清空（否则一次参数拼错的调用会静默抹掉清单） |
| GUI 侧 | T2 停靠浮动待办条（`dockedTodoBar`，位于输入卡上方、仅在模型调用且未清空/未关闭时按需显形，支持展开/收起）；合法 `todo_write` 的 call/result 在转录流中隐藏，非法调用保留可见（`参数无效` + 原始 `args`） |
| 上下文防爆 | `maskHistory` 保留**最后一条** `todo_write` 调用参数原文不被折叠 |
| 回合折叠 | `todo_write` 的 call/result **不参与回合折叠**（`RetagTurns` 里排除）：清单的价值正是事后看整体进度，被收进摘要条就什么都不剩 |
| 判据 | core：`todo_test.go`（正负表 + 边界 + 摘要 + 免 ask A/B + 根代理独有）；GUI：`--todo-probe` 4 相；协议：`fixtures/todo/todo-session.jsonl`（结构基线 8/4/24） |
| ★ 不可机检的边界 | 删除线：`TextWidget` 的 span 状态查询（`HasActiveSpans` / `SpansActiveForLayout`）在 ECDI 侧是 **protected**，无公开读法 ⇒ 探针只断言「三种状态符号齐备」，**不**假装测了删除线 |

#### 4.4.4 `memory_*` 工作区记忆（协议 v7 §3.18，2026-12-14）

**动机**：跨会话的结论（构建约定、踩坑、决策）此前只能落进会话转录或仓库文档——前者被下次会话遗忘，后者不适合记「本项目自己的操作习惯」。

| 项 | 内容 |
|---|---|
| 工具 | `memory_search{query?, type?, path?}` / `memory_read{slug}`（只读，免 ask）；`memory_save{slug, type, summary, content, paths?, refs?}` / `memory_delete{slug}`（写，ask 门控）；**仅根代理**（`depth >= 1` 的工具表里没有这四件） |
| 作用域 | **纯工作区**：`<ws>/AGENTS.md`（`source:"repo"`、`readonly:true`，工具拒绝修改）+ `<ws>/.ecdi/memory/`（`MEMORY.md` 常驻索引 + `topics/<slug>.md` 专题，`.ecdi/.gitignore` 默认忽略）；**不跨工作区**，`--global-memory` 与全局 `data/memory` 已移除 |
| 两层注入 | 常驻层（`AGENTS.md` + `MEMORY.md` + 兼容直连 `.md`）受 `contextLimit × 10%` 预算，超限整份跳过并在 `hello.memories[].skipped` 交代原因；`contextLimit <= 0`（容量未知）时**不做预算裁剪**，不当成 0；专题层不整份注入，只暴露索引摘要 |
| slug 纪律 | `^[a-z0-9][a-z0-9_-]{0,63}$`，路径穿越在 `ValidateSlug` 前置拦截 |
| 过时校验 | `refs` 指向的文件不存在 / 越界 ⇒ `stale:true` + `[待复核]`（检索结果与 GUI 卡同口径） |
| 授权矩阵 | `edit` / `auto`：自动写入 / 删除，发 `[记忆已自动写入 / 删除]` system 提示并入回合检查点回滚；`ask` / `plan`：走 ask 门（`detail.diff` 预览）；Planner 阶段**特许**记忆写工具可用，同时仍拦截代码写入与命令 |
| 协议面 | §3.1 可选 `hello.memories` + §3.18 `t:"memories"` 权威覆盖（写入 / 删除、工作区切换、检查点回滚时下发）；GUI 不扫盘 |
| GUI | 右栏「记忆」卡区分 `[契约]` / `[索引]` / `[专题]`，失效项标黄；HUD 会话副标追加「记忆 N」 |
| 判据 | `memory_tools_test.go` 5 用例（仓库 / 专题分离、edit 自动写 + rollback、ask diff + deny、Planner 放行 + 工作区隔离、delete + stale 检索）；★ **诚实缺口**：GUI 侧尚无专用 `--*-probe`，记忆卡目前只有 Go 侧与协议校验覆盖，回归门不直接断言它 |

#### 4.4.5 `schedule_timer` 会话定时器（协议 v7 §3.19 + I18，2026-12-16）

**动机**：Agent 需要「隔 N 分钟回来检查构建 / 等外部条件」，而阻塞等待会占死一轮对话。

| 项 | 内容 |
|---|---|
| 工具 | `schedule_timer{delay_seconds, prompt, label?}`；`timer_list` / `timer_cancel{timer_id}` 为控制工具（免 ask，同 `job_*`）；**仅根代理** |
| 边界 | `delay_seconds` 1–86400；并发活跃 ≤8；**仅会话内存**，会话退出 / 冻结（`bye` / EOF）全部取消并补发 `cancel(session_closed)`；不跨重启持久化 |
| 到期语义 | 到期后由主循环在 `idle` 注入 `[定时触发 <id>] <prompt>` 唤醒 Agent；若处于 `running` / `waiting`（含 I3 未决 ask）则排队到 `idle` 后补发——**不打断轮次、不违反 I3** |
| 协议面 | `t:"timer"`（`create` / `fire` / `cancel`）+ `caps.timers`；`gui→core timer_cancel` 取消后 core 回 `reason:"user"`（I18 在 `validate.py` 侧机检） |
| 判据 | `timers_test.go` 3 用例（校验 / 取消、ask 暂停缓冲、真实 session 触发 prompt）；GUI `--timer-probe` + `fixtures/timers/oneshot-timer.jsonl`；hostile `timer-fire-before-create.jsonl` 钉 I18 |

### 4.5 workspace（协议 §3.9 真消费）

- `caps` 声明 `"workspace"`；仅 `idle` 受理；未决期间拒绝 `prompt`（忽略并警告）与第二个 `workspace`（`ok:false` + `message`）——与假core 同构（B3）。
- 校验：目录存在且是目录 → `os.Chdir` → 回显规范化路径（绝对、`/` 分隔、无尾随、无 `.`/`..`）；失败 → `ok:false` + `message`，**不切**。
- ★ **不重试降级**：拒绝就是拒绝——静默换目录正是协议 §3.9 存在要禁止的「猜测」。

### 4.6 cancel / 错误 / 退出

- `cancel`（`running` 时合法）→ `http.Request` 级 cancel（不是等这轮跑完）→ `state=cancelled` → `state=idle`；已产生的部分块照常 `block_end(ok:false)`（I6：end 必须各恰一次）。
- API 错误（HTTP 非 2xx / SSE 中断 / 超时）→ `error {fatal:false, message}`（带 `client_id` 若在拒绝 prompt 场景）→ `state=idle`；会话继续。
- `bye` / stdin EOF → `bye {reason:"eof", code:0}` 退出 0；未决 ask/未确认响应随进程消亡，GUI 按协议判定失败（§4 失败路径表）。

---

## §5 安全与信任（引用不改写）

`positioning.md` §4 是本节全部内容，这里只放**指针**：

1. **协议不是安全边界**（§4.1）——stdio 通道传消息，不提供隔离。
2. **ask 门是人在环控制**（§4.2）——让用户看清 agent 打算干什么；拦不住恶意 core。
3. **L1 沙盒内置、L2 隔离仍是运行者前置条件**（§4.3）——2026-11-05 起 `run_command`
   走 Job Object + 受限令牌（fail-closed）；容器 / VM / 受限账户仍由运行者保证。
   第一版只读三件把风险**降**了（不可写、不可执行），**没有除**（可读一切可读文件）——
   「降」不等于「除」，这句必须留着。

---

## §6 验收 / 出口判据

| # | 判据 | 验证方式 |
|---|---|---|
| A1 | `core/` 构建成功（`go build ./...` + `go vet ./...`） | 退出码 0 |
| A2 | **假 core 逐位回归**：下沉 wire 层后，六夹具结构读数逐位不变（demo 8/19/43 · realistic 220/717/1213 · cot 44/934/1044 · scale 2000/4590/8906 · hostile ×2）+ 13 探针仅设计红 + `validate.py` exit 0 | `tools/regress.py` |
| A3 | **真模型端到端**：真实 API 流式回复渲染正常（assistant 文本流 / reasoning 折叠卡 / 工具卡 / usage 用量） | 实跑 + 目视 + 摘要读数 |
| A4 | **真实工具全链**：tool_call → ask → allow → 真执行 → tool_result → 模型续推（GUI 与 core stderr 两侧取证）；deny 路径同验（不执行、模型收到拒绝） | 实跑 + core 日志 |
| A5 | **seq 真实路径零缺口**：真 core 全程 `seqGaps=0`、`violations=0`、`unknownKinds=0` | live 摘要 |
| A6 | **cancel 真取消**：running 中点停止 → API 流即断（stderr 时间戳 vs GUI 读数）→ state 回 idle，可再发 | 实跑 |
| A7 | 退出干净：关窗后 ecdi-core 退出（无僵尸） | 任务管理器 + core 日志 |
| A8 | **读数归档带标注**：`evals/p3-*.json` 落盘，文件内显式标注「真 core 读数，天然浮动，不进回归基线」（positioning §1.2） | 文件 + git |
| A9 | **密钥零泄漏**：stderr 日志、摘要、转录、`bye.reason` 全文无 `--key` 值 | grep 取证 |

---

## §7 已知局限（明确推后）

- **无写工具 / shell**（第二批）——上 shell 前必须在运行者侧落实 OS 级隔离（§5）；
- **`block_end.tokens` 不发**——OpenAI 兼容流式无 per-block token；reasoning 副标不显示（协议允许，§3.5）；
- **`hello.context` 默认不发**——分母未知显示 `—`；要百分比就 `--context` 显式给（B7 真值纪律）；
- **无自动重试**、无多会话 / resume、无长会话上下文管理（§1.2）；
- **单轮内工具并行**不做（模型返回多个 tool_calls 时**串行**逐个 ask/执行）——I3 只允许一个未决 ask，串行是协议最省心的合规形态；
- **密钥管理**第一版形态（参数 / 环境变量）；DPAPI 或凭据管理器推后。

---

## §8 实施回写（v1.1，2026-10-24）

> 依据：条 30（实现回写三件套）· 条 80（描述被改动证伪）。§4 原措辞不抹除，差异以引用保留。

### 8.1 落地清单

| 文件 | 实况 |
|---|---|
| `core/internal/wire/{wire,out,in,workspace}.go` | **只搬运，未做改进**（包注释即纪律）：State/Code、Out（seq+信封字段序+burst 必刷表）、GuiMsg/Parse/StampedLine/ReadStdin、NormalizeWorkspace；NewLogger 增加**密钥全局遮蔽**（每条日志格式化后统一过一遍——「打日志时记得遮」的纪律迟早失效，同 --burst 必刷点教训） |
| `core/{main,session}.go` | 假 core 改引用 wire；emit 变薄包装（唯一附加 = --drop-seq 注入）；**行为逐位不变**由 A2 把门 |
| `core/cmd/ecdi-core/{main,session,llm,tools}.go` | 真 core 全量：flags/密钥卫生、agent loop、OpenAI 兼容 SSE、只读四件 |
| `core/cmd/ecdi-core/{session,tools}_test.go` | **离线 E2E**（脚本化 SSE 服务器）+ 边界单测——真 API 到位前，A3/A4/A6 的**可确定性前身** |
| `core/bin/ecdi-core.exe` | 构建产物；`go build ./... && go vet ./...` 干净 |
| **gui/ 侧** | **零改动**（§2 B2 兑现：协议 v3 契约 GUI 侧本就全实现） |

### 8.2 实施期发现（规格没写、实施时定案的事）

| # | 原规格表述 | 实施后事实 / 定案 |
|---|---|---|
| R-1 | §4 未规定**轮内 stdin 消费者**的设计（只写了 cancel 要打断） | 假 core 的 cancel 本就只在轮间/waitForAnswer 生效；真 core 必须**整轮**有人读 stdin 否则「停止」永远到不了进行中的 HTTP 流。定案 = `turnListener`：cancel/answer/bye 就地处置，**prompt/workspace 进 deferred 队列、轮后按到达态戳处置**——就地处置会和 handlePrompt 的状态写入交错；到达态戳保证「轮内抢跑」不被误判成「轮后到达」（E2E `PromptDuringTurnRejected` 钉住） |
| R-2 | — | **测试先于任何运行抓到协议违规**：`streamBlocks.onDelta` 收尾 reasoning 块后未清 `reasoningID`，`closeAll` 二次发 end——正是 E2E 的 I1 断言（块 start/end 各恰一次）抓的。判据有效性的直接证据：不是测试写完就绿，是它真的红过 |
| R-3 | §6 各判据「验证方式」未写死观测点 | 全部断言走 `wire.Out` 的**真实出站路径**（`newSession` 为此注入 `io.Writer`），不调内部函数看返回值——「函数对、链路通」是两件事（0c buildTitle 教训的延续） |
| R-4 | §4.6「usage 用 API 真值」 | API 没回 usage 就**不发**（协议 §3.7 无强制）；E2E 脚本服务器的 `include_usage` 末尾块覆盖该路径（120/45 真值断言） |

### 8.3 验收状态（对照 §6）

| # | 判据 | 状态 |
|---|---|---|
| A1 | 构建 + vet | ✅ `go build ./... && go vet ./...` 干净；`ecdi-core.exe` 冒烟（缺参 exit 2 带说明 / 握手 / bye / 干净退出） |
| A2 | 假 core 逐位回归 | ✅ `tools/regress.py` **PASS**：六夹具逐位（demo 8/19/43 · realistic 220/717/1213 · cot 44/934/1044 · scale 2000/4590/8906 · hostile ×2）、13 探针仅设计红、REQ-03 live A/B 全过、`validate.py` exit 0 |
| A3/A4/A6 | 真模型端到端 / 真工具全链 / cancel 真取消 | ⏳ **离线前身全过**（脚本化 SSE：全链含思维链分片+参数撕裂聚合 / deny / 豁免 / cancel 打断挂住的流 / 轮内抢跑拒绝 / workspace 切换+新根工具执行）；真 API 验收待 BaseURL/Key |
| A5 | seq 零缺口 | ✅（离线）每条 E2E 全流 `assertSeqContinuous`；真 API 复验待密钥 |
| A8 | 读数归档标注 | ⏳ 待真跑 |
| A9 | 密钥零泄漏 | ✅（单测：stderr 管道真捕获，遮蔽后形态 `key is ***`；冒烟目视复核）+ wire 层全局遮蔽机制 |

### 8.3b 真 API 验收（2026-10-24 补，云知声 u2-flash）

用户提供云知声 OpenAI 兼容端点（`https://maas-api.unisound.com/v1`，**免费至 2026-10 月底**）。
管道级（`.scratch/p3_pipe_driver.py`，仪器在 .scratch 不入库）+ GUI 级两路验收：

| 判据 | 读数 |
|---|---|
| **A3 真流式** | u2-flash 逐 token 流式 34 delta 落 GUI；`reasoning_content` 真实出现并被 reasoning 块接住（b2=英文思维链、b3=中文正文）；usage 真值 710/60（API 返回，非估算） |
| **A4 真工具全链** | read_file 真执行：`tool_call` 块 → ask（allow）→ 真读 README.md → 结果文本回模型（GUI 渲染与模型输入同一份）→ 模型据实作答；`--allow-tools` 豁免路径同验（跳过 ask 直接执行） |
| **A5 seq 零缺口** | GUI 级摘要 **seqGaps=0 / violations=0 / unknownKinds=0 / unknownTypes=0**，protocolDeclared=3；管道级全流逐行扫描无缺口 |
| **GUI 端到端** | `--core core/bin/ecdi-core.exe` 拉起真 core：7 块 / 60 delta / 82 消息，`usageInput=9151 / contextLimit=160000` —— 上下文占用百分比第一次拿到**真 core 的真分母** |
| **A8 归档** | `evals/p3-u2flash-live-1.json`（带「天然浮动，不进基线」标注 + 判据口径说明） |
| **实施期修正** | ★ **真 API 抓到离线 E2E 抓不到的 schema 错误**：tools 定义缺 OpenAI 兼容协议的 `{"type":"function","function":{…}}` 包装层（云知声报 `'tools[0].type' must be 'function'`）——已在 `llm.go` 加 `toolEnvelope`。这正是规格 §8.3 分工预言的那类缺陷：脚本服务器只记录不校验 |

**未验（留待）**：A6 cancel 真取消的 GUI 级实跑（离线前身已过；GUI 级需要交互式点停止，无现成 flag）；workspace 切换的 GUI 级实跑（离线已过）。

### 8.4 下一步

1. ~~**真 API 验收**~~ ✅ 已完成（§8.3b，云知声 u2-flash）；云知声免费至 2026-10 月底，**11 月起需换端点**（`--base-url/--model/--key` 三参即换，无代码改动）；
2. ~~**harness GUI 拉起真 core 的端到端**~~ ✅ 已完成（§8.3b GUI 级，gui/ 零改动兑现）；
3. E2E 接入 `tools/regress.py` 的 `go test ./...` 步骤（当前假 core 回归门不含真 core 测试——登记待办）；
4. A6 cancel 的 GUI 级实跑与 workspace 切换的 GUI 级实跑（离线前身均已过）。

### 8.5 密钥保存与无参启动（2026-10-24 用户拍板，**决策记录，未实施**）

> 背景讨论三方参与：用户（提出配置文件 + 哈希的想法并自我纠正）、外部评审（GPT，建议
> Credential Manager 由 core 自读）、本仓（修正前提后给推荐）。**用户拍板采纳修正版**。

#### 8.5.1 事实前提（讨论中核实，防止方案建立在错误图景上）

- **key 从来不走协议管道**：stdin 六类消息（hello/prompt/cancel/answer/workspace/bye）无任何秘密。
  key 到达 core 的路径是**进程环境继承**——GUI `CreateProcessW` 不传显式 env block，子进程继承父环境。
- **core 侧恰有一条摄入路径**：`--key` > `ECDI_CORE_KEY`，皆空拒启（exit 2）；core 无凭据缓存、无配置文件。
- **GUI 侧零凭据代码**；"两边各造一套"的风险不存在（只有一个读取点）。
- ⇒ 真正的决策点是**谁解析凭据**，不是"走不走管道"。

#### 8.5.2 拍板结论（D4–D7）

| # | 决策 |
|---|---|
| **D4** | 凭据存储 = **Windows Credential Manager**（`CredWriteW/CredReadW`），读写**都在 GUI 侧**。core **不接触**凭据 API——保住"零第三方"（Go 标准库与 `x/sys/windows` 均无 `CredRead` 绑定，core 自读要么引依赖要么手写 syscall，且把 core 绑死 Windows）。目标名命名空间：`ECDI.FakeHarness.v1.Provider.<provider-id>`（多提供商 = 多目标名） |
| **D5** | 传递 = `CreateProcessW` **显式 `lpEnvironment` 注入** `ECDI_CORE_KEY`——不经协议、不经命令行、不经任何文件。core 侧 `--key/ECDI_CORE_KEY` 接缝**保持不变**（继续服务于手工管道调试的独立运行场景） |
| **D6** | 非秘密配置（base-url / model / provider-id / **凭据目标名引用**）持久化在本地 JSON 配置文件；**配置文件永不携带密钥值**（dsh 的 refs 模式：存名字不存值）。v3 起另存 `name`（显示名，可重复）——见 §9.5 |
| **D7** | 目标体验 = **无参数双击启动**：有配置 → 直连默认提供商；无配置 → **首次运行设置对话框**（三个字段：BaseURL、APIKey、模型）。BaseURL/模型进配置文件，APIKey 进 Credential Manager |

#### 8.5.3 外部评审约束清单 → 现状对照

| GPT 约束 | 现状 |
|---|---|
| key 不进日志/转录/错误详情 | ✅ **已满足且更严**：wire 层 `NewLogger` 全局遮蔽 + A9 单测（stderr 管道真捕获）；实施后需把 A9 **扩展到 GUI 侧**（GUI 自己的日志/摘要同样不得含 key） |
| 读取失败 → 明确非敏感错误 | ✅ 已满足：缺 key = exit 2 带说明 |
| 连接测试失败不自动删 key、不判无效 | ✅ 已满足：API 错误走 `error(fatal:false)` 显式显示 |
| 稳定命名空间 | ⬜ 随 D4 实施（采纳 `ECDI.FakeHarness.v1.Provider.<provider-id>`） |
| 清理输入缓冲区 | ⬜ 随设置对话框实施（C++ 侧小事） |
| core 保留独立凭据存储接口（跨平台） | ✅ 天然满足：core 只认环境变量，本身就是那个接口 |

**诚实边界**（GPT 与 positioning §4 同一句话）：Credential Manager 防的是**静态文件读取**；
同一 Windows 用户上下文的程序仍可枚举凭据、检查进程内存——这不是安全边界，是 at-rest 卫生。

#### 8.5.4 实施注意（登记，实施时逐条核）

- `ChildSource::Start` 需新增显式 env block 参数（当前继承父环境）。取舍：**显式 block**（干净、
  不污染 GUI 全进程环境）vs GUI 进程 `SetEnvironmentVariable` 后靠继承（简单但全进程可见）——倾向前者，实施时定。
- key 在 GUI 侧的内存生命周期：CredReadW → 注入 env block → **尽早释放**；不落 GUI 可读字符串的长期持有物。
- 配置文件位置：用户目录（不进仓库、不进安装目录），具体路径实施时定（%APPDATA% 或本地 home 目录，参考 dsh 的 HOME 形态）。
- 无配置的首启降级：`--core`/`--replay` 手动模式**保持可用**（诊断与回归路径）；设置对话框只做"无参数时"的默认入口。
- ECDI 侧**无新需求**（普通 Widget 即可搭对话框），不触铁律。
- 时机：**独立 GUI 功能批次（P3.5 候选）**，与 MCP host 无强耦合——修正本节早先"等 MCP host 立项"的说法；
  dsh 式 describe（只报 set/source/writable、不回显值）与多提供商目录在多提供商需求出现时再引入。

#### 8.5.5 实施回写（2026-10-24 深夜，P3.5 已落地）

**落地清单**：`gui/src/Credentials.{h,cpp}`（CredWriteW/CredReadW 薄封装 + 密钥零错误文本）、
`gui/src/AppConfig.{h,cpp}`（%APPDATA%\ecdi-fake-harness\config.json；**结构体无密钥字段**——防泄漏靠类型）、
`ChildSource::Start`（见 R-5）、设置面板（中栏视图，占 scroll+composer 槽；key 输入框用
ECDI P1 的 `TextBox::EchoMode::Password`——显示层打点、数据层不变）、菜单「设置」入口、
无参启动分支（`--help` 承载用法文档）、`--config <path>` 路径覆盖（探针隔离）、`--settings-probe`。

**实施期发现（规格没写、实施时定案的事）**：

| # | 事实 |
|---|---|
| R-5 | **手搓环境块废弃，改"启动环境层"**（dsh 的 launching-environment 同层）：GUI 进程 `SetEnvironmentVariableW("ECDI_CORE_KEY",…)` + `lpEnvironment=nullptr` 继承。原方案（父环境复制+覆盖+显式传入）在当前启动环境**恒报 87**（ERROR_INVALID_PARAMETER），负对照（nullptr）正常 ⇒ 缺陷确在块本身；**未决问题**：87 的精确成因（环境块规模超限的假说未验证）。保证不变：key 仍不经协议/命令行/配置文件。设置对话框只读路径同构（CredReadW → m_coreApiKey → spawn 前注入） |
| R-6 | **探针跨 tick 推进点必须铺满所有会话形态**：--settings-probe 的派发点第一版只放在 replay settle 分支，save 之后活动会话已是 live ⇒ tick 走 live 分支提前 return，stage 1 永不推进（摘要只有 2 相）。reasoning-probe"第一版只放末尾"教训的再现——这次是"分支维度的遗漏" |
| R-7 | **固定等待窗口对进程冷启动太紧**：session-live 首版 400ms 一锤定音，偶发 LinesReceived==0（新 exe 首启抖动）。改 5s 轮询（每 tick 回看，超时才判红） |
| R-8 | **判据自家的 bug 让负对照不可观测**：first-run 相的 scroll 检查写成 `!bad.empty() &&`——只有先红了才查，而面板默认可见恰好让第一判通过 ⇒ M4（投影缺失）永远绿。修成独立判后 M4 立刻红。负对照"NOT-RED"先查判据、再查实现 |
| R-9 | **真 API 的 schema 校验是离线 E2E 结构上抓不到的类（第二例）**：Go 可变参数零实参 = **nil slice** ⇒ `"required":null`，DeepSeek 严格校验 400。与 toolEnvelope 同类；curl 复测三变体全过时更说明必须 dump **实际序列化字节**对拍，不能拿手写等价物测 |
| R-10 | **`cmdkey` + Git Bash 的 MSYS 路径转换坑**：`/generic:` `/pass:` 被转成 `C:/Program Files/Git/...`，凭据值实际只存进 "s"——而产品的日志掩码形态（`work***pace`）当场暴露了这件事。教训：写凭据走 ctypes `CredWriteW`，不过 shell |

**验收**：`--settings-probe` 5 相（first-run / save / session-live / env-check / cleanup）
**×3 连跑全绿**；负对照 `.scratch/probe_settings_negctl.py` **4/4 RED**（M1 摘注入→session-live 红
[lines=0 exited=no]、M2 配置带 apiKey 字段→save 红[结构性泄漏]、M3 跳过 CredWrite→save 红[凭据缺失]、
M4 投影缺失→first-run 红[scroll+composer 未腾槽]）+ clean 全绿；全量回归 **PASS**（六夹具逐位 +
13 探针仅设计红 + REQ-03 live A/B + validate exit 0）；**DeepSeek 官方端点无参启动全链**
（预置凭据 + 配置 → TryAutoConnectFromConfig → 真模型 → read_file 真执行 len=38702 → 结果回模型 →
232 delta；seqGaps=0/violations=0/unknownKinds=0；usage 真值 12134）——A8 归档
`evals/p35-deepseek-noarg-live-1.json`。密钥零泄漏复核（tracked 文件 grep = 0）。

**R-11（用户实测抓到，同日修）**：双击 exe 的默认 cwd = `gui/build/Release`，`ResolveCoreExecutable` 只查 cwd 和 exe 目录两个固定点 ⇒ 找不到仓库根布局的 `core/bin/ecdi-core.exe` ⇒ 自动连接失败、首启面板里保存也失败（同一函数）⇒ **"会话没有输入框"的死胡同**（设置面板占满中栏、保存又永远失败）。修法 = 从 cwd 与 exe 目录**向上找祖先**（≤6 级，同时覆盖仓库根跑 / Release 目录双击 / 平铺安装布局），已用"无 corePath 的配置 + Release 目录启动"的截图实测连通；面板另加「关闭」按钮（无 live 会话时补引导通知，composer 回归、发送得到诚实的「只记录」降级——不是无声空白）。★ 教训：无参启动的**验收截图全在仓库根 cwd 下跑的**，双击场景（exe 目录 cwd）一次都没拍过——"能跑"的路径覆盖 ≠ 用户实际路径覆盖。

**R-12（用户实测抓到，同日修）**：设置面板**从未 SetSize** ——布局契约 F2/D9"只管摆位不管尺寸" + VerticalLayout(fillCrossAxis=false) 不拉伸 ⇒ 面板 0×0，`IsVisible()==true` 但画不出任何东西。用户看到的"点击设置没浮窗"和更早的"首启没有输入框"是**同一个缺陷的两面**（中栏：scroll/composer 藏了、面板零尺寸 ⇒ 一片空白）。修法 = 显式 `SetSize(560, 400)`；探针 first-run 相增加**几何判据**（GetWidth/GetHeight 回读，<400×<300 判红）——`IsVisible()` 只是标志，看不见像素。截图实证后 probe 5 相全绿、全量回归 PASS。★ 教训是 0c/STEP2 那条老账的第三次出现：模型侧回读（IsVisible/GetText）看不见几何，**面板类 UI 的首秀必须截图**。

**登记未做**：`--settings-probe` 未接入 `tools/regress.py`（第 14 条探针，同前）；R-5 的 87 成因；设置界面暂不暴露 context 字段（真值纪律下 0 = 不发 hello.context，GUI 显示 —）。

#### 8.5.6 环境变量作为 key 的**兜底来源**（2026-10-27 用户提出，**已实施**）

> 用户问：「可不可以像 DSH 那样，大部分内容写入配置文件，APIKey 这种写入环境变量？」

**先校正事实**：DSH 并不是把 key 放环境变量。它的形态是 `~/.credentials` 引用库 + 三级解析
（`seam > env > .env`）+ describe 不回显 + per-request 解析（2026-10-24 记录）；env 只是**三级
来源之一**。而本仓的对应关系是：

| 面 | 现状 | 结论 |
|---|---|---|
| 非秘密配置 | `config.json`（D6） | 「大部分进配置文件」**已经做到** |
| 值 vs 引用 | 配置只存 `credentialTarget`（引用名），不存值 | dsh 的 refs 模式**已经做到** |
| 传输 | 启动环境层 `ECDI_CORE_KEY` / `ECDI_PROVIDER_<SAN>_*`（D5 / R-5） | **已经是 env** |
| core 摄入 | `main.go` 启动即扫 `ECDI_PROVIDER_*_KEY` | **本来就支持** |

⇒ 缺的从来不是能力，是**契约与可见性**：env 供 key 这件事今天半隐式生效（spawn 对没有缓存
key 的提供商 `continue`，不覆盖继承来的变量），但 UI 不认、契约没写、出错也看不出 key 来自哪。

**拍板（用户 2026-10-27）**：**不把存储搬到环境变量**，而是把它登记为**兜底来源**，
优先级写死「**凭据库 > 环境变量**」。

**为什么不做成主存储**（Windows 用户环境变量的四条硬伤）：

| 面 | 凭据管理器（D4） | 用户环境变量 |
|---|---|---|
| 静态存储 | DPAPI 密文 | **明文**进 `HKCU\Environment`，`reg query` 直接可读 |
| 可见面 | 主动按名字读的程序 | 用户启动的**每个**进程都继承（终端 / 编辑器 / 崩溃上报） |
| 生命周期 | 能 `CredDelete` 回收 | 删提供商也删不掉 ⇒ **孤儿密钥永久驻留** |
| 失效模式 | 缺失即明确报错 | **陈旧值陷阱**：`setx` 之后旧 shell 里的进程仍是旧值 ⇒ 401 无法归因 |

另有三条小坑：`setx` 的 1024 字符截断；变量名由 id 派生 ⇒ 与 §9.5 **同一个 sanitize 撞名**
问题（`a.b` 与 `a-b` 同名）；Windows 环境变量名大小写不敏感。

**实施契约**：

- 变量名 = `ECDI_PROVIDER_<SAN>_KEY`，`SAN = EnvSanitizeProviderId(id)`（与 core `sanitizeProviderID` 同规则）。
- 解析优先级：① 面板里填的 key（写入凭据库）→ ② 凭据库已有值（**留空 = 轮换语义不变**）→ ③ 环境变量。
- 命中 env 时：key **不写入凭据库**（env 是来源不是存储），但**必须进 `m_providerKeys` 内存缓存**
  —— 否则 spawn 拿不到 `ECDI_CORE_KEY`（无 key 的 core 直接 exit 2），「切走再切回」也会失效。
- 来源必须**可见**：保存后提示带 `（key 来自环境变量）`；选中提供商时提示
  「编辑 X——key 留空保持不变；来源：凭据库 / 环境变量 / 无」。
- 三者都缺 ⇒ 拒绝保存，错误里**点名该设哪个变量**（`缺少环境变量 ECDI_PROVIDER_<SAN>_KEY`）。
- 只读**本进程继承来的**环境变量，**不读注册表**：`setx` 之后从旧 shell 起的 GUI 继承不到，
  必须如实报缺失，而不是给一个「看起来配好了」的假象（就是上表那条陈旧值陷阱）。
  已知边界：`AppSession` 每次 spawn 也会把这些变量写进本进程环境（R-5 启动环境层，值取自
  凭据库），所以「凭据被外部删掉、但本进程早先注入过」时仍读得到——**值是对的、spawn 确实会用它**，
  判据不受影响；来源标签描述的是「spawn 时用哪里的值」，不是这条值最初由谁录入。
  不做来源追踪是刻意的（需要启动快照 + 探针钩子，收益只覆盖一个重启即自愈的场景）。
- `ECDI_CORE_KEY` **不参与兜底**：它是 core 的独立调试接缝（D5），GUI 侧恒覆盖它；
  把它当来源会让「第二个提供商误用第一家的 key」这类错配成为可能。

**改动点**：`App.h` / `AppSettings.cpp`（`ProviderKeyEnvName` / `ReadEnvProviderKey`、
`OnSettingsSave` 的凭据分支、`CacheProviderKeys` 回落、选中提示）；`ProbeSettings.cpp`
（新增 `env-key-ok` / `env-key-missing` 两相 + cleanup 扩到「env 来源不得落库」）。
**core 侧零改动**。

**验收**：`--settings-probe` 由 8 相增至 **10 相**全绿——`env-key-ok`（凭据库无、只设环境变量
⇒ 保存被接受 + 配置落盘 + **凭据库仍无该目标名** + key 进了缓存 + 提示含「环境变量」）、
`env-key-missing`（清掉环境变量 ⇒ 保存被拒 + 提示点名变量 + 配置里没有半成品）。

**探针踩点（登记）**：面板在 save 相之后是**隐藏**的（模态浮层），新增相必须先
`SetSettingsVisible(true)` 再填字段/点击，并**断言面板可见**——否则点击落在转录上，
判据会退化成「保存没生效」，把「仪器没摆好」误报成「功能坏了」（假红）。

**文案预算（登记，实测）**：`settingsHint` 是 `SetSize(520, 18)` 的**单行不换行**标签，
超出直接裁。GDI 实测（Microsoft YaHei / 12pt / 96dpi）：既有最长一条 476px；本批初版写的
「环境变量 X 未设置（凭据库也无该提供商）」**688px**、「已保存并连接：X / model（key 来源：
环境变量）」**548px**——都会被裁掉尾巴。改后三条为 464 / 490 / 453px。教训：**这类固定尺寸
标签的文案不能凭感觉写长**，`GetText()` 读回永远是全文（探针绿），被裁的只有像素。

**登记未做**：真机交互验证（用户 `setx` 后双击启动）；`--settings-probe` 仍未接入 `regress.py`。

---

## §9 P3.6：多提供商 + 模型热切换（2026-10-25 实施，协议 v4）

> 用户需求四连：① 浮窗观感（底色/文字排版）；② 多 baseURL+APIKey；③ 类似发送框/检查器的
> 模型切换器，**等上一个模型完整输出完再切**；④ 上下文/输出长度挡位（200K/500K/1M；4K~64K）。
> ③ 需要 core 在不丢对话历史的前提下热切换 ⇒ 协议增量（v4，只增不改，`PROTOCOL.md` §9 已更新）。

### 9.1 协议 v4 增量（§9 版本表同步）

| 项 | 内容 |
|---|---|
| gui→core `model` | `{t,id,provider,model?,context?,maxOutput?}`——**仅 idle 合法**；排队语义在 GUI（running/waiting 时入 `queuedModelProvider`，state=idle 时兑现）。「等上一个完整输出完」由此兑现，core 侧对非 idle 到达回 ok:false。★ 2026-10-27：`model?` 用于**同一提供商下换模型**（省略 = 沿用注册表；两者都空 ⇒ 必须 ok:false，不得放行空模型名） |
| core→gui `model` ack | I10 同族：id 匹配 + ok 布尔 + ok:false 带 message；成功回**实际采用**的 provider/model/context/maxOutput（**I11**） |
| `usage.context`（可选） | §3.1 的「按轮覆盖」未定项定案：分母经 usage 逐轮下发，GUI 取最近一次 |
| hello | `protocol:4`；caps 增 `"model"`（GUI 无此 cap ⇒ 隐藏切换器，I5 路径照旧） |
| fake-core | **停在 protocol 3**（回归基线不动；GUI 接受 ≤4） |

### 9.2 多提供商凭据（仍不进协议）

GUI 为配置里**每一家**注入 `ECDI_PROVIDER_<SAN>_{ID,URL,KEY,MODEL}`（SAN = 双端同规则的
非字母数字→'_'大写；core 端 `sanitizeProviderID` 与 GUI 端 `EnvSanitizeProviderId` 注释互指）；
`ECDI_CORE_KEY` 仍指初始提供商。core 启动扫环境建注册表，`model` 消息按 id 寻址——
**切走再切回**靠 `--provider-id` 把初始提供商也注册进表。

★ 2026-10-27：补 `_MODEL`。此前 core 建注册表时恒写 `Model: ""`，非初始提供商切过去后
请求体是 `"model": ""` —— 端点必报错，「切得过去、用不了」。`model` 消息现在也能覆盖它，
但 env 是「切过去就能用」的那条路（老 GUI 不发 `model` 字段时它是唯一来源）。

### 9.3 实施期发现

| # | 事实 |
|---|---|
| R-13 | **环境变量后缀判断必须对"名字"做**：首版对整行（"NAME=value"）做 `HasSuffix("_URL")`——尾部是 value，注册表**恒空**。cmd 纯环境直测立刻定位。教训同 MSYS 路径转换那类：环境解析的判据对象是名字，不是行 |
| R-14 | 检查器「模型」卡片 + 设置面板提供商列表 = 两个动态行容器，都走 `*Dirty → tick 重建`（同 sidebar 族）；面板列表点击 = 选编辑目标（● = 当前连接、[编辑中] = 编辑目标） |
| R-15 | 热切换**不丢 history**——agent loop 的 messages 原样带给新模型（这是热切换与"重开会话"的全部区别）；`model` 切换不改 state（控制面，同 workspace） |

### 9.4 验收

`--settings-probe` 扩到 **8 相**（新增 switch-ok：向当前提供商发切换 → ack ok:true 回环；
switch-bad：未知提供商 → ok:false + 通知）×全绿；双提供商无参启动 → core 注册表
`2 entries (initial="api.deepseek.com")`（stderr 实证）；全量回归 **PASS**（fake-core 基线不动）；
`validate.py` 认识 v4 后 9 夹具全绿。**诚实边界**：双**真**提供商的会话中切换（DeepSeek ⇄ 云知声）
需要真凭据在环+交互点击，本轮以离线回环（同提供商 ok / 未知 ok:false）+ 注册表实证覆盖，
真切换留给用户交互验证（检查器「模型」卡片点行即切）。

**登记未做**：真双提供商交互切换的截图实证；`--settings-probe` 接入 regress.py（第 14 条）；R-5 的 87 成因。

---

## §9.5 提供商身份（id）与显示名（name）分离（2026-10-27 用户提出；同日**已实施**，见 9.5.7）

### 9.5.1 问题：派生主键把网络地址当成了身份

现状（P3.6 落地形态）：`ProviderConfig::id` 由 `ProviderIdFromBaseUrl()` 从 baseUrl 的 **host**
派生，用户不可指定；而 UI 又把这个 id 当名字显示（设置面板列表 `id · model`、模型芯片
`id › model`、HUD 副标题）。实测用户配置里存的就是 `"id": "maas-api.unisound.com"`。

id 同时承担**四类外部契约**，所以它不是一个"显示字段"：

| 绑定面 | 形态 |
|---|---|
| 凭据目标名 | `ECDI.FakeHarness.v1.Provider.<id>`（D4 命名空间） |
| 进程环境变量 | `ECDI_PROVIDER_<SAN>_URL / _KEY / _ID / _MODEL`（§9.2） |
| 协议寻址 | `model` 消息的 `provider` 字段（v4） |
| 默认提供商 | `defaultProviderId` |

由此已经出过两次事故，都不是"显示不好看"：

- **同 id 配置互相覆盖**：同一 host、不同 path 或不同模型的两份配置 id 相同 ⇒ v2 `Load`
  走 `Upsert` 去重，**实测 8 份塌成 1 份**（`AppConfig.cpp` v2 分支注释）；
- **删除越界崩溃**：「删除所选」原按 id 过滤 = 同名全家一次删光，删空后再取 `providers[0]`
  越界（`AppUiMain.cpp` P4 修复注释）。

根因一句话：**派生主键无法表达"同一端点的两个模型 / 两把 key"**。用户要给它们分别命名，
就必须让身份由用户**声明**，而不是从地址里猜。

### 9.5.2 D8 拍板结论（用户 2026-10-27）

| 项 | 决策 |
|---|---|
| 字段拆分 | 拆两个：`id`（**识别名**，机器键，**唯一**）+ `name`（**显示名**，**可重复**，仅用于界面） |
| 唯一性判据 | **sanitize 后大写相等即冲突**，不是原字符串比较。理由见下 |
| 字符集 | `[A-Za-z0-9._-]`，非空，≤64；**不允许空白、中文、`/`** |
| id 可变性 | **可改，但需确认 + 失败回滚**（用户在三档里选定这一档，见 9.5.3） |
| 显示名缺省 | `name` 为空 ⇒ 界面回落显示 `id`。不引入"无名"状态 |
| 协议不动 | `--provider-id` 与 `model.provider` 继续传 **id** ⇒ **core 侧零改动**，协议仍 v4 |

**为什么唯一性要按 sanitize 后判**：id 会变成环境变量片段（非字母数字 → `_`、转大写，
见 `AppSettings.cpp` 的 `EnvSanitizeProviderId`）。所以 `abc` 与 `ABC`、`a-b` 与 `a.b`
在环境变量里是**同一个名字**，会静默互相覆盖——校验若按原字符串判，用户会看到"保存成功"
但其中一家的 key 被顶掉。core 侧 `sanitizeProviderID` 回退匹配（`session.go`）说明它也踩过
同一个坑；两端的判据必须同一条规则。

**为什么显示名可重复但不能是唯一线索**：两行同名时用户点不准。凡出现同名的地方（设置面板
列表、模型切换弹窗）必须带**副标**（id 或 host）；模型弹窗既有的「同名×N」标黄防呆逻辑沿用。

### 9.5.3 id 改名 = 一次凭据迁移（选定档位的执行契约）

用户选的是"可改但需确认"。执行顺序固定，禁止出现中间态：

1. 面板弹确认（说明"改识别名会迁移该提供商的凭据"）；
2. 用**新**目标名 `CredWrite` 同一把 key；
3. 成功后才删旧目标名；
4. 更新配置文件（`id` / `credentialTarget` / `defaultProviderId` 若指向它）；
5. 若当前 live 会话正是这家 ⇒ 走既有重连路径（`model` 切换或重开会话，按 cap 决定）。

任一步失败 ⇒ **全量回滚**：删掉已写的新目标名、配置文件不落盘、面板留在编辑态并给出
具体错误。**禁止"配置文件已改、凭据没迁"** —— 那正是无参启动会静默失效的形态。

### 9.5.4 配置迁移 v2 → v3

- `ProviderConfig` 增 `name`；`AppConfig::version = 3`；`Load` 接受 **1 / 2 / 3**。
- v1/v2 载入时 `name` 缺失 ⇒ `name = id`：老配置**观感不变、凭据不断、`defaultProviderId`
  语义不动**，下次 `Save` 自动升级为 v3。
- `ProviderIdFromBaseUrl()` **降级**为「新增时 id 留空的兜底初值」，不再是 id 的唯一真相
  （其注释需同步改，否则下一个读者会以为派生仍是契约）。
- §8.5.2 D6 的字段清单补 `name`（非秘密，进配置文件）。

### 9.5.5 改动面（实施时逐条核）

| 文件 | 改动 |
|---|---|
| `AppConfig.h/.cpp` | `name` 字段、`version = 3`、Load 迁移、Save 落 `name`、`ProviderIdFromBaseUrl` 注释降级 |
| `AppUiMain.cpp` | 字段区**最前**加「识别名 / 显示名」两输入（新增时都清空；选中已有项时两字段可编辑，id 改动走确认）；列表行文本改 `name · model`（`●` / `[编辑中]` 标记不变） |
| `AppSettings.cpp` | `OnSettingsSave` 不再派生 id；加字符集 + sanitize 后唯一性校验；id 变更走 9.5.3 迁移分支；提示语改 |
| 显示侧 | `AppSettings.cpp`（HUD 文案 / 模型芯片 / 提供商列表）、`AppHud.cpp` 副标题 → 显示 `name`（空回落 id） |
| 探针 | `ProbeSettings.cpp` / `ProbeTranscript.cpp` 里对提供商**列表行文本**的判据要同步（行文本由 id 变 name）；摘要若输出 provider 键序需重建基线 |
| 文档 | 本节 + §8.5.2 D6 + `PROTOCOL.md` 无需改（协议仍传 id） |

### 9.5.6 验收判据（实施时）

- **迁移**：拿真实 v2 配置载入 ⇒ `name == id`、`credentialTarget` 不变、`defaultProviderId`
  不变、`Save` 后文件 `version == 3`；
- **冲突**：`abc` 与 `ABC`（或 `a-b` 与 `a.b`）并存 ⇒ 保存被**拒**并给出明确提示，不静默覆盖；
- **改名**：凭据新目标名存在 + 旧目标名不存在 + 配置文件 id 已更新；**负对照** = 令
  `CredWrite` 失败 ⇒ 配置文件逐字节不变（回滚生效）；
- **显示**：同名两家在列表/弹窗中可区分（副标存在）；
- `--settings-probe` 增一相（rename），全量 `regress.py` PASS。

**登记未做**：本轮只更新规格，代码未动；`name` 是否进摘要/探针输出、id 改名的确认框形态
（面板内提示 vs 独立弹窗）留待实施时定。

### 9.5.7 实施记录（2026-10-27，同批落地）

**两处 9.5.6 的留白，已定：**

| 留白 | 结论 | 理由 |
|---|---|---|
| 确认框形态 | **面板内二次确认**（第一击只问不做，第二击执行） | 仓里没有通用 modal；为一个低频动作引入遮罩/焦点/ESC 一整套，代价远大于收益。而「保存」按钮本来就在手上。命中条件 = (旧 id, 新 id) **完全一致**，中途改任一处就重新问——否则会出现「确认过 A→B，实际执行了 A→C」 |
| `name` 进不进摘要 | **不进** | `AppSummary.cpp` 里根本没有 provider 字段（grep 证实），所以不存在「重建摘要基线」这件事。`name` 只进配置文件，纯显示 |

**四处与 9.5.3 原文的偏差（都是有意的，逐条给理由）：**

1. **删旧目标名的时机调换**：原文是「③ 成功后才删旧目标名 → ④ 更新配置文件」，
   实现改成 **写新 → 配置落盘 → 删旧**。反过来（先删旧再落盘）一旦 `Save` 失败就是
   「旧凭据没了、新配置没写」的双向丢失；按实现的顺序，最坏只留一个**孤儿旧目标名**
   （可诊断、无损，且会在通知行里明说）。「禁止配置文件已改、凭据没迁」这条原文意图不变。
2. **改名 + live 会话 ⇒ 强制重开会话**，不看 cap。原文写「走既有重连路径（`model` 切换
   或重开会话，按 cap 决定）」，但**热切换在改名场景下必然失败**：core 的提供商注册表
   在 spawn 时就按 id 建好了，运行中的 core 不认识新 id ⇒ 发过去只会拿到 `ok:false`。
3. **改名 + 纯环境变量供 key ⇒ 允许继续用旧变量名**，并在通知行里点名
   「环境变量仍是旧名 `ECDI_PROVIDER_<旧 id>_KEY`」。env 是**来源**不是存储，搬不了；
   不这么做的话，纯 env 供 key 的提供商一改名就永远保存不了（报「缺少环境变量新名」）。
4. **结果反馈走通知行，不走 `settingsHint`**：成功路径紧接着就 `SetSettingsVisible(false)`，
   而 hint 住在面板里 ⇒ 写进 hint 等于没写。这也顺带解释了既有那几条
   「已保存并连接…」为什么其实只在探针里可读。

**显示侧的单一入口**（分散写 `name.empty() ? id : name` 必然漏一处）：

- `HarnessApp::ProviderDisplayName(const ProviderConfig&)` / `ProviderDisplayLabel(id)`——
  后者在 id 不在配置里时**原样返回 id**（历史会话 / 刚删掉的提供商 / 回放夹具都会走到）。
- 五处显示点全部改走它：设置列表行、模型弹窗分组、顶栏模型 chip、检查器「提供商」行、
  HUD 副标题。
- 同名时带 `(id)` 副标（规格 9.5.2）；行文本按 **UTF-8 码点**截断（`ClampDisplay`），
  不交给 GDI 尾部硬裁——那会切出半个汉字。

**探针新增五相**（`--settings-probe` 四相 + `--delprov-probe` 一相）：

| 相 | 判据 |
|---|---|
| `rename-src` | 探针自己造一家**有凭据**的提供商（回放跑法下 case 0 那家根本不存在，依赖它会把「仪器没摆好」报成「改名坏了」） |
| `rename-confirm` | 第一击**什么都没变**：配置文件**逐字节**等于点击前、新目标名无凭据、旧目标名还在。★ 只查「hint 里有'再点保存确认'」是自欺——「问了但也顺手改了」同样能过 |
| `rename-ok` | 凭据搬到新名且值不变、旧名已删、配置里 `"id":"新"` 在且 `"id":"旧"` 不在、`"name"` 已落、`"version":3`、`defaultProviderId` 跟随 |
| `rename-conflict` | 撞已有的另一家 ⇒ 被拒 + 配置文件逐字节不变 + 没写凭据（唯一性校验唯一的负对照） |
| `load-migrate`（delprov） | regress 写的 `version:2` 配置载入后每家 `name == id`——v2→v3 迁移的**唯一真实入口** |

★ 判据细节：改名相里断言「旧 id 不在」必须带 `"id":"` 前缀。baseUrl 里仍含旧 host
（端点没换，只换了身份），裸搜旧 id 会永远命中，那条判据就永远绿/永远红、没有判别力。

**负对照实测**（确认闸真的有牙）：把确认闸写成恒假（`if (false && ...)`）后重跑，
`rename-confirm` 四条子判据**全部**报红（did not ask / config already rewritten /
new credential written / old credential vanished），`rename-ok` 因面板已关而报
"probe precondition"。改回来即全绿。

### 9.6 配置迁移 v3 → v4：provider 1—N model（2026-10-27）

**问题**：v3 把 `model` / `context` / `maxOutput` 钉在提供商上，而凭据目标名按 id 派生
（一 provider 一把 key）⇒ 同一端点加第二个模型必须**复制整条 provider 并重新录入密钥**，
而那把 key 本来是同一把。实测用户就是被这一步挡住的（另有一个 core 侧 bug 让复制也走不通，
见 §9.2 的 2026-10-27 补记）。

**结构**（`AppConfig.h`）：

| 层 | 字段 | 理由 |
|---|---|---|
| 提供商 | `id` / `name` / `baseUrl` / `credentialTarget` | 端点 + 凭据，一家一把 key |
| 模型 | `models[]` = `{name, context, maxOutput}` | **容量参数是模型属性**：同一端点 glm-4.6 与 glm-4-flash 的窗口本来就不一样 |
| 激活 | `activeModel`（存**名字**不存下标） | 下标在删模型时漂移，名字不会；配置 diff 也可读 |

**迁移**：`Load` 接受 **1 / 2 / 3 / 4**。v1/v2/v3 的顶层三元组折叠成 `models[0]`，
`activeModel` = 那个名字 ⇒ `id` / `credentialTarget` / `defaultProviderId` **一个都不动**
（老配置的 key 不断、默认提供商不变）。`models` 里无名的条目跳过——空模型名会让请求体
变成 `"model": ""`，端点必报错（与 core 侧同一条纪律）。

**双写**：`Save` 同时写 `models[]` + `activeModel` 与顶层 `model/context/maxOutput`
（= 激活值）。真身是 `models[]`；顶层三行是给"只认顶层字段"的旧读取路径留的降级口。
两者都从 `Active()` 生成，**结构上不可能各说各话**。

**访问器**：`Active()` / `ActiveModelName()` / `ActiveContext()` / `ActiveMaxOutput()`，
外加 `MutableActive()`（空表时 push 一个空项）。迁移后 `models` 恰好一项，取值与 v3 老字段
逐字节相同 ⇒ 既有读点改访问器**不改行为**，这就是「UI 不动也能跑」的实现方式。

**回落规则只有一条**：`activeModel` 找不到 ⇒ `models[0]`。不引入"无激活"状态——那会让
"这个 provider 能不能用"多出一个中间态，UI 与探针都得再判一次。

**判据**：`tools/appconfig-migrate-test.cpp`（41 条，文件头有编译命令）。覆盖 v3 折叠 /
`id` 与 `credentialTarget` 逐字节不变 / `defaultProviderId` 不变 / Save 落 v4 且双写 /
v4 往返幂等（**二次 Save 逐字节相同**，否则每次启动都在改文件）/ 悬空 `activeModel` 回落 /
**多模型往返**（两个模型都在、顺序不变、激活指针与双写顶层三元组都跟激活值）。
★ 它没进 `regress.py`（那里不假设 MSVC 可用），所以**改 `ProviderConfig` 或
`AppConfig::Load/Save` 时必须手工跑它**。

**多模型 UI（第三步，2026-10-27）**：设置面板在「提供商列表」与字段之间插一张
**模型子列表**——列出编辑目标那一家挂的模型，`●` = 该家激活模型、`[编辑中]` 标黄 =
保存时被替换的那一个；下面是「新增模型 / 删除模型」两个按钮。

| 动作 | 语义 | 关键实现 |
|---|---|---|
| 点模型行 | 填字段 + 记编辑目标 | `m_editingModelName`（**存名字不存下标**：Save 会重排 `models[]`） |
| 新增模型 | 清空编辑目标 ⇒ 保存时**追加** | 三个容量字段一并清空（留着旧值像"已经配好了"） |
| 保存 | 表单这个**顶替**编辑目标，其余原样保序 | 合并源 = `oldId ? oldId : m_editingProviderId`；同名撞车直接拒 |
| 删除模型 | 只删选中那个，激活项改嫁 `models[0]` | 每家至少留一个（core 侧无模型 = 切过去必 `ok:false`） |

★ 合并源必须取 `m_editingProviderId`：`oldId` 只在**改名**时非空，拿它当合并源的话
普通保存（改容量 / 加模型）根本不进合并段，而 Save 走 `Upsert` **整条替换** ⇒ 同家其它
模型被静默冲掉。这一脚由探针 `multi-merge` 钉住（负对照实测：改回 `oldId` ⇒ 红
`adding a second model dropped the first one`）。

**已收口（本轮）**：多模型 UI / `RequestModelSwitch` 早退判断改比 `(provider, model)` /
`RebuildModelPopupList` 同名计数改按 `模型名 → provider 集合` / 分母串味（见 §9.7）。

**有意留下**：

1. 顶栏弹窗切换只改**会话**，不改配置的 `activeModel` ⇒ 下次启动回到配置里那个模型。
   这是 v3 起的既有语义，多模型下更明显；要改等于引入"会话级偏好是否持久化"的产品决策。
2. 探针**绕过按钮接线**：`multi-add/merge/del` 三拍直接清 `m_editingModelName`、
   直接调 `OnSettingsDeleteModel()`，不合成点击（列表是动态重建的，行坐标要另算）。
   ⇒ 逻辑面有机读判据，**接线本身**只有一行 `[this]{ OnSettingsDeleteModel(); }` 可目视核对。
3. 模型子列表 > 3 行时钳到 108px 且**不滚动**（与提供商列表同一取舍），溢出项看不见、
   也没有"另有 N 项"底注。等"一家挂到 4 个以上模型"成为真实反馈再说。
4. 保存即激活：没有「编辑 A 的容量但保留 B 为激活模型」的路径（表单那个永远成为激活项，
   按钮文案已写明）。

### 9.7 `context` / `maxOutput`：省略 ≠ 0（2026-10-27 第三步）

拆层后容量参数**跟着模型走**，于是"这个模型没标容量"必须能被表达。原来的实现是
`> 0 才覆盖`，省略与 0 无法区分 ⇒ 切到未标容量的模型时：

- `usage.context` 仍是上一个模型的分母 ⇒ GUI 拿 A 的容量除 B 的用量，**百分比是假的**；
- 请求体仍带上一个模型的 `max_tokens` ⇒ 端点可能直接 400。

**改法**：`wire.GuiMsg.Context/MaxOutput` 改 `*int64`（nil = 省略），core 侧
`if msg.Context != nil { s.ctxCapacity = int(*msg.Context) }`；GUI 侧
`ProtocolWriter::Model` **总是写**这两个字段（0 = 清零）；`model` ack 的 `context`
GUI 也要能认 0（落到 `ctxCapacity = 0`，显示 `—`）。协议文档见 `protocol/PROTOCOL.md` §4。

**判据**：`.scratch/provider-model-e2e.py`（8 条，真 core + 脚本化 SSE 服务器）。
F 组验"显式 0 ⇒ ack 回 0、请求体不带 `max_tokens`、usage 不带 `context`"；
G 组是它的反向对照（正整数必须生效，防"一律清零"这种过修）；H 组验"省略 ⇒ 沿用现值"
（老 GUI 的兼容路径不得被带坏）。★ 它不在 `regress.py` 里：回放跑法碰不到 HTTP 请求体。

