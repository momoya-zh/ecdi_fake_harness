# ECDI_fake_harness 协议 v7

> **这个文件的定位**：`core`（Go）与 `gui`（C++ / ECDI）之间**唯一的契约**。
> 它先于两侧任何一行实现存在——因为 GUI 可以只看它就能跑起来。
> 状态：**v7**（2026-12-05；v6 于 2026-11-05 起；v5 于 2026-11-04；v4 于 2026-10-25 / 10-27 增补；v3 于 2026-10-20；v2 于 2026-10-14；v1 起草于 2026-10-03）。改这份文件 = 改协议版本号。
>
> ★ **订正（2026-11-04）**：本行此前停在 v3，v4（多提供商 / `model` 热切换）只登记在 §4、§3.11、§5 与 §9 的版本表里，**头部没回写**——与账本头部曾落后于 §6 是同一类漂移，记此以免再犯。
>
> ★ **v6 → v7**：新增 `job` 之后的第五个控制面概念——**权限模式**：`hello.caps` 增 `"permission"`，`hello` 增可选 `permission`（`plan` / `ask` / `edit` / `auto`）；gui→core 新增 `mode` 请求（§4），core→gui 新增 `mode` 确认（§3.15）；新增不变量 **I15**。★ 语义变化的边界：`plan` 档只读规划（裁表并硬拒写/命令/MCP）；`ask` 档 = v6 行为逐位不变；`edit` 档只把 `write_file` / `edit_file` 从 ask 门里放出来（工作区内且不在 `.git/` 下）；`auto` 档在 L1 沙盒就绪前提下自动放行工作区写工具与非破坏性命令，`.git/`、越界、MCP 与删除/破坏性命令仍逐次过 ask 门。★ 升主版本的理由：`edit`/`auto` 让部分操作不再弹窗，v6 GUI 不认识 `hello.permission` ⇒ 会静默自动执行，必须靠版本门上界拒绝（§9）。
>
> ★ **v4 → v5**：新增 `agent`（子代理生命周期，core→gui 控制面）与 `block_start` 的可选 `agent` / `parent`；新增不变量 **I12 / I13**；`hello.caps` 增 `"agents"`。★ 仍遵守「只增不改」：七个 `kind` 的语义、`state` 的含义、`ask` 的既有字段**一个都没动**，只是给块加了一层「它是谁做的、由谁派发的」归属信息。
>
> ★ **v2 → v3**：新增 `workspace` 切换/确认；GUI 提交 prompt 时立即显示带 `client_id` 的本地用户气泡，core 回显同 id 作为确认（不重复创建）；夹具仍是 core→gui 的规范转录流。
>
> ★ **v1 → v2 改了什么**（2026-10-14）：
> ① §3.3 新增 `kind:"reasoning"`（思维链取得**一等公民**位置，不再是「未知 kind」）；
> ② §5 新增不变量 **I8**（未知 `kind` 必须中性渲染 + 显式提示）；
> ③ §7 新增 `reasoning` 的渲染形态（**默认收起，点击展开，箭头翻转**；已结束文案变 `已完成`）；
> ④ §3.1 新增 `hello.context`（**上下文占用百分比的分母**——此前协议里没有任何容量字段）；
> ⑤ §3.5 新增 `block_end.tokens`（思维链标题的 token 副标）。
> ★ **为什么这需要升主版本**：新增 `kind` / 字段本身都是「只增」的（旧 GUI 按 I5 忽略，不崩不丢），
> 但 **I8 是一条新的义务**——它约束的是「遇到不认识的东西时**必须**怎么做」，
> 属于契约面的扩大，不是纯数据面的追加。按 §9 第 3 条（改语义 ⇒ 主版本 +1）从宽处置。

---

## 0. 为什么是「假」harness

`gui` 是**协议的渲染器**。协议定好之后，GUI 可以对着**手写/录制的 JSONL** 跑完整个界面，
既不需要 Go 核心，也不需要模型。于是：

- 界面与流式渲染能**在没有 agent 的情况下**被开发与度量；
- 同一份夹具可以**离线重放**，成为回归基线；
- 项目的第一个可交付物是**评估 ECDI 的数据**，而不是一个 agent。

这是 ECDI 里 `RecordingBackend` 那个套路的第二次使用。

---

## 1. 编码与分帧

### 1.1 仓库编码约定

★ **这条曾经写错过**（v3 订正）：早先的表格把行尾与 BOM 混成「文本一律 BOM + CRLF」，
而仓库里行尾从来是 LF、BOM 从来按文件不同。代价是有人**照着这张表**把 `PROTOCOL.md`
与 `validate.py` 改成了 CRLF 并剥掉 BOM —— 一次「照文档办事」制造了两份坏文件。

**轴一：行尾。** `.gitattributes` 声明 `* text=auto eol=lf`，`git ls-files --eol` 对每个
文本文件都回 `i/lf`。**仓库里存的就是 LF，没有例外。** 工作区里的 CRLF 副本是本地工具留下的
漂移，提交时归一化、`checkout` 后消失 —— **不要拿工作区字节当约定**。
唯一有协议依据的硬要求落在 `*.jsonl`：分帧靠 `\n`（§1.2），所以 CRLF 与 BOM 都是错的，
由 `validate.py` 的 `read_fixture` 每次运行时实测（报 `ENC`）。**这是本仓库唯一可强制的编码规则。**

**轴二：BOM。** 实测 139 个文本文件中 37 个带 BOM、102 个不带，与扩展名无关
（`README.md`、`status.txt`、`core/*.go`、`protocol/*.md|py`、`gui/src/` 的 19 个文件带；
`.gitignore`、`LICENSE`、`gui/src/App.cpp·App.h·main.cpp·Theme.h` 等 6 个、
全部 `*.jsonl`、全部 `evals/*.json` 不带）。复现命令见 README「编码约定」。

★ **BOM 不是编译正确性问题**：`gui/CMakeLists.txt:20` 给 `harness_gui` 传了 `/utf-8`
（自初始提交 `f243579` 起），MSVC 不看 BOM 也知道源文件是 UTF-8——`gui/src/App.cpp` 带
31692 个非 ASCII 字符、无 BOM，编译干净。（`C4819` 属于**没有** `/utf-8` 的构建，
比如 ECDI 自己的工程。）保留按文件的 BOM，理由只有一条：**逐字节回归基线的可比性**。
⇒ 规则是「**别动它**」，不是「统一它」。

### 1.2 分帧

- **一行一个 JSON 对象，`\n`(LF) 结尾**，行内不得有裸换行。
- 两侧各自独立地按行读；**读到不完整的最后一行（EOF 截断）必须报错，不得静默丢弃**。
- 未知字段**必须忽略**（前向兼容）；未知 `t` 值**忽略并记录**（不得崩溃）。
- 流里不允许 pretty-print（一行就是一整条消息）。

### 1.3 子进程输出的编码（2026-11-05）

core 执行 `run_command` / 后台作业时，**负责把子进程输出转成 UTF-8 再上协议**：

- Windows 控制台程序（cmd 内建命令、老工具、按 CP936 输出的运行时）吐 GBK；
  协议与 GUI 只接受 UTF-8（`encoding/json` 会把非法字节替换成 U+FFFD，中文整段变「？」）。
- 判定是**探测式**：整段合法 UTF-8 ⇒ 原样；否则按 GBK 解；平台没有 GBK 解码器
  （非 Windows）⇒ 逐字节替换，**不静默丢内容**。一段恰好也是合法 UTF-8 的 GBK
  字节会被当成 UTF-8（探测的固有边界，不改协议）。
- 后台作业是流式的：纯 ASCII 立即透传（两种编码里 ASCII 同字节），首个非 ASCII
  字节才判定编码；判定后按该编码续解，跨读边界的半个字符被扣住、作业结束时补出。
  `output` 事件与 `job_output` 的切点都对齐到 UTF-8 字符边界。
- ⇒ `tool_result.output` 与 `job.output.text` **保证是合法 UTF-8**；
  `job.output.bytes` / `dropped` 按**转码后**字节计。
- **不覆盖**：`read_file` 的文件内容仍按 UTF-8 解释（非 UTF-8 文件显示替换字符）。
  文件是用户内容、不是进程输出，本节的探测策略不适用。

---

## 2. 信封

每条消息都是：

```json
{ "t": "<类型>", "seq": 0, "ts": "2026-10-03T10:40:00.000Z" }
```

| 字段 | 必填 | 说明 |
|---|---|---|
| `t` | ✅ | 类型判别符，见 §3 / §4 |
| `seq` | ✅ | **每方向独立、从 0 起、严格递增**。缺口 = 丢失，见 I4 |
| `ts` | core→gui 必填 | ISO-8601 UTC（毫秒）。**回放的节奏唯一来源**（§8） |

`seq` 与 `ts` 不是装饰：它们**就是**评估指标 ①③ 的量具（§10）。

---

## 3. core → gui 消息

### 3.1 `hello`

握手的**第一条**消息。新会话 `seq` 必须为 0；通过 `--resume` 恢复的会话 `seq` 从 `lastSeq + 1` 续起（§7.1）。

```json
{"t":"hello","seq":0,"ts":"...","protocol":3,"core":"0.1.0","session":"s-0001","caps":["tools","ask","workspace"],"context":128000}
```

| 字段 | 说明 |
|---|---|
| `protocol` | 协议**主版本**。GUI 的版本较低时必须拒绝并显示错误（§9） |
| `core` | 核心版本，仅用于显示 |
| `session` | 会话 id；`--resume` 时回放同一 id |
| `caps` | 能力声明，GUI 据此决定是否显示对应交互。★ **v3**：支持工作区切换的 core **必须**声明 `"workspace"`；未声明的 core，GUI **不得**显示工作区选择器。★ **v5**：支持子代理的 core **必须**声明 `"agents"`；未声明 ⇒ GUI **不得**显示代理卡、`toolDefs` 也不该出现 `task`（§3.12）。★ **v6**：`"jobs"`（§3.13）与 **`"mcp"`**（2026-11-05 增补，MCP Host 已注册 ≥1 个外部工具；**纯信息性**——GUI 只在 `hello.mcp` 在场时显示 MCP 状态，未知 cap 必须忽略，不得据此拒连）。★ **v7**：`"permission"`——支持运行期权限模式切换的 core **必须**声明；未声明 ⇒ GUI **不得**显示档位控件、**不得**发 `mode` 请求（对它是未知消息，I5 忽略并记录）。★ **v7 增补（2026-12-12）**：`"checkpoints"`——支持回合级文件检查点与回退的 core **必须**声明；未声明 ⇒ GUI **不得**显示撤销按钮、**不得**发 `checkpoint` 请求（对它是未知消息，I5 忽略并记录；§3.16）。★ **v7 增补（2026-12-13）**：`"orchestrator"`——启用双模型规划-实施编排器的 core **必须**声明，并可附带 `hello.orchestrator` 对象（`enabled` / `phase` / `approval` / `planner.{provider,model,context?}` / `executor.{provider,model,context?}`）。★ **v7 增补（2026-12-15）**：`"timers"`——支持一次性会话定时器的 core **必须**声明；GUI 用它在 `--timer-probe` 判定能力支持，产品面的定时器状态以 `t:"timer"` 消息为准（★ 已知滞后：当前消费端不对 `timer` 做 cap 门控，未声明 cap 的 core 发 `timer` 仍会被显示；§3.19）。 |
| `permission` | ★ **v7 新增（可选）**：当前权限模式，`"plan"` / `"ask"` / `"edit"` / `"auto"`。**只在声明了 `caps.permission` 时发**；缺 cap 时**不得**发（GUI 按 `ask` 处理并不显示控件）。切换走 §3.15 |
| `context` | ★ **v2 新增（可选）**：上下文窗口容量（**token 数**）。= 「上下文占用百分比」的**分母** |
| `mcp` | ★ **2026-11-06 增补（可选，仍属 v6，只增不改）**：MCP Host 的**启动期状态快照**（见下）。字段：`source`（`explicit` / `workspace` / `global`；空 = 未发现配置）、`config`（实际读取的路径；显式路径不存在时为用户给的那个路径）、`services`（`[{name, tools, transport}]`，**按服务名升序**；`tools` = 已注册进模型工具表的数量，撞名消解后仍被跳过的不计；`transport` 可选：`stdio` / `http` / `sse`，GUI 只对远程显示它）、`failed`（`[{name, error}]`，按服务名升序）、`disabled`（被 `"disabled": true` 跳过的服务数）、`problem`（配置层错误：解析失败 / 显式路径不存在）。`services` / `failed` **恒为数组**（可为空，不得为 `null`）。★ **在场规则**：只要发现或尝试过配置就发（全部失败 / 全部禁用也发）；完全没配置则**不发**。★ 与 `caps.mcp` **正交**：`caps.mcp` 只表示"已注册 ≥1 个外部工具"，校验失败时 GUI 必须靠 `hello.mcp.failed` 显示失败，**不得**用 `caps` 反推。★ 这是启动期快照，不是实时状态；服务运行期崩掉 / 自动重启走 `system` 块（hub 的死亡/重启通告），不在这里改写历史。运行期状态覆盖走 `t:"mcp"`（§3.14，2026-11-07 增补） |
| `memories` | ★ **v7 增补（2026-12-14，可选）**：工作区记忆的启动期快照（`items` 数组，与 §3.18 `memories` 同构）。**仅当有记忆项时发**；缺席 = 无记忆，GUI 不显示记忆卡。每项字段见 §3.18。运行期权威覆盖走 `t:"memories"`（§3.18） |

★ **`context` 为什么必须存在（2026-10-14）**：用户要求显示「上下文已占用的百分比」。
**百分比必须有分母**——而 v1 的协议里**没有任何字段**给出容量（`usage` 只有 `turn`/`input`/`output`）
⇒ 此前那两根用量条只能拿 `max(input, output)` 当分母，即**拿输入跟输出比**，**无意义**。
- **可选**：core 不知道容量（或模型未声明）时**可以不发**。此时 GUI **必须**显示 `—`
  而**不得**猜测或按 0 处理（分母未知 ⇒ 百分比无定义）。
- **量纲**：token 数（与 `usage.input`/`output` 同量纲），**不是**字节/字符。
- ⬜ **未定**：是否允许**按轮覆盖**（同一会话切模型 ⇒ 容量变）。当前只认 `hello` 这一个来源；
  真需要时按 §9「只增不改」加可选 `usage.context`。

### 3.2 `state`

```json
{"t":"state","seq":1,"ts":"...","value":"running"}
```

| `value` | 含义 |
|---|---|
| `idle` | 空闲，可接受 `prompt` / `workspace` |
| `running` | 正在处理 |
| `waiting` | **阻塞在一个未回答的 `ask` 上**（I3） |
| `cancelled` | 因 `cancel` 而停止 |
| `error` | 致命错误，随后进程退出 |

### 3.3 `block_start`

转录块的开始。**每个 id 只能出现一次**（I1）。

```json
{"t":"block_start","seq":2,"ts":"...","id":"b2","kind":"assistant"}
{"t":"block_start","seq":3,"ts":"...","id":"b1","kind":"user","client_id":"p1","text":"帮我看看 README"}
{"t":"block_start","seq":4,"ts":"...","id":"b3","kind":"tool_call","name":"read_file","args":{"path":"docs/README.md"}}
```

| `kind` | 用途 | 附带字段 |
|---|---|---|
| `user` | 用户输入；core 规范回显须带 `client_id`，GUI 按 id 确认临时气泡（§4） | `text`、`client_id`、`images?`（可选，1–4 个非空工作区相对路径字符串组成的数组，无图时省略；超过 4 个违反 I9）
| `assistant` | 模型输出（通常流式） | — |
| `reasoning` | ★ **思维链**（开源推理模型在回答前流式吐出的推理过程） | `text`（流式走 `delta`） |
| `tool_call` | 一次工具调用 | `name`、`args`（原样 JSON 对象） |
| `tool_result` | 对应的结果 | `for`（被引用块的 id） |
| `system` | 系统提示 / 分隔 | `text` |
| `error` | 错误 | `text` |

可选 `text`：块的**初始文本**。最终文本 = `block_start.text` + 该块所有 `delta.text` 顺序拼接。

★ **`tool_call.name` 不是协议面**（2026-12-05 明确）：协议**不枚举**工具名，也不规定
GUI 必须认识哪些名字。GUI 对自己认识的 `name` 可以走专用渲染（`task` → 委派卡、
`mcp__*` → MCP 卡、`todo_write` → 待办清单卡），对不认识的一律按普通工具行渲染
（正文 = `args` 美化）——这就是 I8 的精神在**块内**的延伸。反过来，core **不得**假设
GUI 认识某个名字，任何「界面必须按 X 显示」的语义都不能靠这个名字承载。
⇒ 新增一件纯显示型工具**不升协议版本**：`todo_write`（待办清单）就是这样落地的，
它在协议上只是一个 `tool_call` + 一个 `tool_result`。

★ **v5 可选归属字段**（两个都可缺；缺省 = 根代理的块、不由谁派发）：

| 字段 | 含义 |
|---|---|
| `agent` | 产出该块的**子代理 id**（对应某条 `agent phase=start` 的 `id`）。★ 缺省 = 根代理 ⇒ **根代理的块不得带它**（根代理没有 id） |
| `parent` | 发起这次委派的那次 `tool_call` 块 id（即 `task` 调用所在的块）。★ 只在**子代理的块**上有意义 ⇒ 带 `parent` 必须同时带 `agent`（I13） |

```json
{"t":"block_start","seq":18,"ts":"...","id":"b7","kind":"tool_call","name":"grep","args":{"pattern":"agent"},"agent":"a1","parent":"b3"}
```

★ **为什么加在 `block_start` 上而不是新开一种块**（2026-11-04 用户定调）：子代理吐出来的东西**仍然只是七种 kind 之一**——它的「思考」是 `reasoning`、它的工具调用是 `tool_call`。若为子代理新开 `kind`（如 `subagent_tool_call`），就把「内容是什么」与「谁做的」两件事揉进了一个判别位，而且会与 I8「未知 kind 中性渲染」的路径搅在一起。归属是**正交维度** ⇒ 用正交字段表达。

★ **`reasoning` 为什么是一等公民（v2 新增，2026-10-14 用户定调）**：用**开源推理模型**
（DeepSeek-R1 / QwQ 一类）时，core 会在回答前**流式吐出思维链**。它不是「另一种 assistant
文本」——三处都不同：① **长**（常是回答的数倍）；② **流式**（逐 token，每个 `delta` 都可能
触发重绘）；③ **默认不渲染**（用户多数时候不想读，故**收起**）。这三条合起来是一个**独立的
负载形状**，也是评估指标 ①/④ 的直接来源。

★ **它的存在方式 = 正式的 `kind`，默认收起**（渲染形态见 §7）：
- **必须是一等公民**，不是「未知 `kind` 的兜底路径」——否则「未知 kind 要中性渲染」这条
  通用规则会把它和真正的未知值混为一谈，且渲染形态无处规定；
- **默认收起**（用户口径：「默认应当不渲染」）——收起是**渲染层**行为，**不影响协议**：
  core 照常把完整思维链流式发完，GUI 负责折叠显示。★ 这与「协议不该管渲染」一致：
  `reasoning` 在**传输层**与 `assistant` 无差别，差别只在 §7 的渲染映射。

> ⚠️ **向后兼容**：v1 的 GUI 不认识 `reasoning` ⇒ 按 I5 走「未知 `kind` 中性渲染」路径
> （可见气泡 + 显式提示）。**不崩、不丢内容**，只是不折叠。这正是 I5/I8 存在的意义。

### 3.4 `delta`

流式增量。同一块的多次 `delta` 按 `seq` 顺序拼接。

```json
{"t":"delta","seq":5,"ts":"...","id":"b2","text":"我先看"}
```

### 3.5 `block_end`

块的终结。**此后该块永不再变**（I6）。

```json
{"t":"block_end","seq":13,"ts":"...","id":"b2","ok":true,"summary":"共 3 段"}
{"t":"block_end","seq":20,"ts":"...","id":"b8","ok":false,"summary":"2 项失败"}
{"t":"block_end","seq":41,"ts":"...","id":"b9","ok":true,"tokens":1843}
```

| 字段 | 说明 |
|---|---|
| `ok` | 该块是否成功 |
| `summary` | 可选短摘要（工具卡标题用） |
| `tokens` | ★ **v2 新增（可选）**：该块的 token 数。**`reasoning` 块**用它做标题副标（§7） |

★ **为什么 `tokens` 放在 `block_end` 而不是 `block_start`**：token 数**只有内容产完才知道**
——`block_start` 时正文还没流过来。放 `block_start` 会逼 core 要么预知（不可能）、
要么先发后改（违反 I6「`block_end` 之后只读」的精神）。
★ **可选**：core 不算 token（或用的分词器不报）时可以**不发**。此时 GUI **不显示**该副标，
**不得**用字符数冒充实测 token 数（那是**编造读数**，比不显示更糟）。

### 3.6 `ask`

权限门 / 提问。**core 会阻塞**直到 GUI 回 `answer`（一次只能有一个未决 `ask`，I3）。

```json
{"t":"ask","seq":29,"ts":"...","id":"q1","kind":"permission","question":"允许修改 docs/README.md 吗？","options":[{"key":"allow","label":"允许"},{"key":"deny","label":"拒绝"}],"default":"deny"}
{"t":"ask","seq":30,"ts":"...","id":"q2","kind":"clarify","question":"希望采用哪种存储方案？","options":[{"key":"1","label":"SQLite","description":"本地单文件，支持 SQL 查询"},{"key":"2","label":"JSONL","description":"纯文本追加，零依赖"}],"multiSelect":false,"allowCustom":true,"default":"dismiss"}
```

> `default` 只在 GUI 侧超时/关闭时使用；正常路径必须显式回答。
> `kind:"clarify"`（v7 增补，不升主版本）：用于 `ask_user` 结构化澄清卡（2–6 个选项，支持 `options[].description`、`multiSelect` 多选与 `allowCustom` 自定义输入），仍严格受 **I3** 约束；旧 GUI 若不识别 `clarify` 扩展字段，可回落问句文本。
> `kind:"plan"`（v7 增补，不升主版本）：用于 `propose_plan` 方案确认卡（携带 `plan` 方案正文、`options` 批准模式选项如 `approve_edit`/`approve_ask`/`approve_auto`、`allowCustom:true` 修改意见输入、`default:"revise"`），仍严格受 **I3** 约束；用户批准后 core 在 `running` 态紧随推送一条带 `askId` 的 `t:"mode"` 消息同步切换权限模式。

★ **v5 可选 `detail` 字段**（2026-11-05 增；可缺；缺省 = GUI 只显示 `question` 问句文本，
与 v4 行为逐位一致）。`question` 是一行摘要，审阅用的结构化数据放这里——
**让用户看清一个「可信但会犯错」的 agent 打算干什么**，不能只靠截断的问句。

| 字段 | 约束 |
|---|---|
| `detail.tool` | **必带且非空**：`write_file` / `edit_file` / `run_command` / `task` / `mcp` / `web_fetch` 之一（未来可增） |
| `detail.path` | write_file / edit_file：目标文件（工作区相对） |
| `detail.diff` | write_file / edit_file：**unified diff 文本**（core 以当前磁盘内容算，context 3 行；超长截断并标注）。新文件 = 全 `+` 行；内容无变化 = 空串。edit_file 的 diff 是**替换片段**的 diff（`old_string`→`new_string`），整文件上下文在 `tool_call` 块的 `args` 里 |
| `detail.replaceAll` | edit_file：布尔，缺省 false |
| `detail.command` / `detail.cwd` / `detail.timeoutSeconds` | run_command：完整命令（**不截断**）/ 实际工作区根 / 生效超时秒 |
| `detail.background` | run_command：布尔，缺省 false；true = 后台作业（v6），提案卡标注「后台」 |
| `detail.task` / `detail.tools` / `detail.maxTurns` / `detail.timeoutSeconds` | task 委派：任务全文 / 授权只读工具集 / 轮数与墙钟预算 |
| `detail.server` / `detail.toolName` / `detail.argsKv` | mcp（**2026-11-06 增补，与 GUI 渲染分支同批**）：配置里的服务名 / **真实工具名** / 参数键值行 `[{k, v}]`。`toolName` 必须是经 hub 查回的真名——压缩名 `mcp__<srv>__<t>` 是给模型的，给人看的是 `git.status` 不是 `git_status`。`argsKv` 的键字典序排序（wire 上 JSON 对象无序）、值已 JSON 文本化（core 备好行，GUI 不猜对象语义）；单值超 2048 码点截断（尾 `…`），原始参数全文仍在 `tool_call` 块的 `args` 里；空参数 = 空数组 |
| `detail.url` / `detail.timeoutSeconds` / `detail.note` | web_fetch（**2026-12-09 增补**）：完整请求 URL（不截断） / 生效超时秒 / 安全与截断说明（公网 HTTP/HTTPS SSRF 防护、2MB 与字符上限） |

- **`detail` 是渲染数据，不是不变量对象**：`validate.py` **不**校验它的内部结构（与 `block_start.args` 同一地位——最坏后果是 GUI 回落问句文本，不存在序完整性风险，故不造机器检查）。
- **`detail.tool` 是判别式，不是描述字段**：它决定 GUI 走哪一支渲染，所以 core **不得**在这里放复合名。★ 已知案例（2026-11-05）：MCP 工具（`mcp__<srv>__<tool>`）曾被塞进 `detail.tool`——判别值不是枚举里的一支，卡片建出来、默认展开、里面一行垃圾；当日撤销，MCP 改为**不带** `detail`（问句回落）。★ 2026-11-06 与 GUI 渲染分支同批放开：判别值固定 `"mcp"`，服务名与真实工具名拆进 `server` / `toolName`（见上表）——教训保留：**给判别式喂它不认识的值，等于假装有提案**。
- **GUI 兼容义务**：`detail` 缺失、非对象、`tool` 未知或字段缺失 ⇒ **回落问句文本**，不得崩、不得显示空卡（I5 精神在字段层的应用）。
- **core 义务**：`diff` 以**批准前**的磁盘内容计算（只读；执行仍在批准后）——审批时刻看到的就是将要发生的事。

★★ **`ask` 是「合作性契约」，不是安全边界**（2026-10-14 补，用户定调）：
- **能检测**：I3 让「没阻塞就继续发消息」在**消息序**上看得出来（§5 的可机检形式）。
- **拦不住**：一个想跑 `rm -rf` 的 core **不必先问我们**。

⇒ 想把它当安全机制用是**用错工具**。但它在**另一个用途上必要且有效**：
**让用户看清一个「可信但会犯错」的 agent 打算干什么**（人在环控制）。

★ **本协议是渲染契约，不提供任何隔离**：L1 沙盒由 core 内置（`run_command` 的 Job Object / 受限令牌，
见 `docs/l1-sandbox-plan.md`）；更高层级的 L2 隔离仍是**运行者**的责任（容器 / VM / 受限账户）。
详见 [`docs/positioning.md`](../docs/positioning.md) §4。

### 3.7 `usage`

```json
{"t":"usage","seq":40,"ts":"...","turn":3,"input":18422,"output":913}
{"t":"usage","seq":40,"ts":"...","turn":3,"input":18422,"output":913,"context":200000}
```

| 字段 | 说明 |
|---|---|
| `context` | ★ **v4 新增（可选）**：当下的上下文容量分母（token 数）。**按轮覆盖** `hello.context`（§3.1 的「未定」项就此定案：模型热切换会改变容量，分母经 `usage` 逐轮下发）。GUI 取**最近一次** `usage.context`；缺省时退回 `hello.context`；两者皆无 ⇒ 显示 `—`（分母未知，不猜） |

### 3.8 `error`

```json
{"t":"error","seq":41,"ts":"...","fatal":false,"message":"工具超时"}
{"t":"error","seq":42,"ts":"...","fatal":false,"message":"忙：正在处理上一轮","client_id":"p2"}
```

| 字段 | 说明 |
|---|---|
| `fatal` | `true` ⇒ 随后进程退出；`false` ⇒ 会话继续。★ **缺字段按 `false` 处理**（见下） |
| `message` | 可直接显示的短句 |
| `client_id` | ★ **v3 新增（可选）**：被**拒绝**的那条 `prompt` 的 id |

★ **为什么 `error` 要带 `client_id`（v3 补严）**：§4 规定「core 拒绝时 GUI 把临时气泡标为失败」，
但原草案**没有说 GUI 怎么知道是哪一条被拒**。靠 `state` 回 `idle` 只能说明「没在跑」，不能定位气泡；
靠超时更糟（超时不是协议事实）。⇒ v3 要求：core **拒绝一条 `prompt`** 时，必须回一条
`fatal:false` 的 `error` 且带**该 `prompt` 的 `client_id`**。GUI 收到即把对应临时气泡标失败并**不**并入规范转录。
- 不带 `client_id` 的 `error` 是全局错误（照旧显示），**不得**被任何临时气泡认领。

★ **`fatal` 缺字段 = `false`（v3 明确）**：`fatal` 在字段表里是必填，但现实里总有实现漏写。
缺字段时 GUI **按非致命处理**，理由与 §9 同一条：**宽容比拒连更安全**。把缺字段当致命，
会让一条普通的「忙：正在处理上一轮」把会话判死、并让所有未确认气泡集体标失败——那是一个
**协议错误的效果**，而不是协议事实。
- 真正致命的 core 不需要靠这个字段：它会 `exit`，GUI 从 EOF 一样能判定断连（§10）。
  即「缺省 `false` 不会掩盖真致命」，只是不在**缺证据**时替 core 宣布死刑。

### 3.9 `workspace`（core → gui）

工作区切换结果。`request_id` 必须对应 GUI 发起的请求；成功时回显规范化后的实际路径，失败时提供可显示原因。GUI **仅在成功响应后**更新当前工作区；失败保留原工作区。

**受理规则（v3 补严）**：core **仅在 `idle` 接受 `workspace` 请求**；一次只允许**一个未决工作区请求**（请求发出到收到响应之间，GUI 不得发起第二个 `workspace`；core 对第二个请求直接拒绝并回 `ok:false` + `message`）。**竞争规则**：工作区请求未决时，GUI 必须**禁用发送**（不得同时发起 `prompt`）；core 在未决期间收到 `prompt` 或第二个 `workspace` 属于**交错操作，必须拒绝**——`prompt` 忽略并警告，第二个 `workspace` 回 `ok:false` 且 `message` 说明原因。切换成功后，GUI 更新当前工作区，后续工具调用以新目录为基准。

```json
{"t":"workspace","seq":1,"ts":"...","request_id":"w1","ok":true,"path":"D:/work/project"}
{"t":"workspace","seq":2,"ts":"...","request_id":"w2","ok":false,"path":"D:/bad","message":"目录不存在"}
```

| 字段 | 必填 | 说明 |
|---|---|---|
| `request_id` | ✅ | 对应 GUI 请求的 id，一份流内互不相同（I10） |
| `ok` | ✅ | 布尔。**必须**是 `true` / `false`，不得用 `1` / `"yes"` |
| `path` | ✅ | 成功 = **core 实际采用的规范化绝对路径**；失败 = 被**拒绝的请求路径原文** |
| `message` | `ok:false` 时必填 | 可直接显示的原因 |

★ **`path` 的规范化规则（v3 补严，供字符串比对）**：绝对路径；分隔符统一为 `/`；无尾随 `/`（根目录除外）；
不含 `.` / `..` 段。★ 这条不是洁癖——「工作区显示与 core 实际目录一致」是 v3 的完成标准之一，
而 GUI 只能拿**字符串**跟自己的显示比对；没有规则就只能比出「看起来差不多」。

★ **`workspace` 不改变 `state`**：它是控制面操作，不是一轮对话。core 处理期间**不得**发 `running`/`idle`
——否则 §6 的按钮使能门控会把一次目录检查当成一轮生成。

★ **未决请求在断开时算失败**：GUI 发出 `workspace` 后，若先收到 `bye` / EOF / `fatal:true` 的 `error`
而未收到对应响应，则按**失败**处置——保留原工作区，不得假定成功。这与 §4 的临时气泡失败规则同源。

### 3.10 `bye`

core 退出前的**最后一条**。

```json
{"t":"bye","seq":42,"ts":"...","reason":"eof","code":0}
```

| `reason` | 含义 |
|---|---|
| `eof` | stdin 关闭，正常收尾 |
| `cancel` | 被取消 |
| `error` | 异常退出，配合 `code` |

---

### 3.11 `model`（core → gui，确认）

`model` 切换请求的确认，形态与 `workspace`（§3.9）同族。**仅在 `idle` 受理**（§4）：
切模型发生在对话轮之间——「等上一个模型完整输出完再切」的责任在 **GUI 侧排队**
（running/waiting 时不得发出，state 回 `idle` 后才发）；core 对非 idle 到达的请求
回 `ok:false` + `message`（与交错拒绝同规则）。

```json
{"t":"model","seq":43,"ts":"...","id":"m1","ok":true,"provider":"api.deepseek.com","model":"deepseek-flash","context":200000,"maxOutput":32000}
{"t":"model","seq":43,"ts":"...","id":"m1","ok":true,"provider":"deepseek.com","model":"deepseek-v4-pro","context":500000,"maxOutput":16384,"thinkingStyle":"reasoning_effort","thinkingEffort":"high"}
{"t":"model","seq":44,"ts":"...","id":"m2","ok":false,"provider":"bad.host","message":"未知提供商（启动时未注入该提供商的凭据）"}
```

| 字段 | 必填 | 说明 |
|---|---|---|
| `id` | ✅ | 对应请求的 id，一份流内互不相同（**I11**） |
| `ok` | ✅ | 布尔 |
| `provider` | ✅ | 提供商 id（成功 = 已采用；失败 = 被拒绝的请求原文） |
| `model` | `ok:true` 时必填 | 切换后的模型名（请求带了 `model` ⇒ 该值；否则 ⇒ 该提供商注册表里的名字） |
| `context` / `maxOutput` | `ok:true` 时必填 | 已采用的容量分母与输出上限（请求未带 ⇒ 回显 core 现值；请求带 0 ⇒ 回 0，见 §4「省略与 0」） |
| `thinkingStyle` / `thinkingEffort` | 可选 | 已采用的思考参数（**非空才回显**）：值为空串时 core 省掉该字段，GUI 必须把「字段缺席」读成「= 不发送思考参数」 |
| `role` | 可选 | ★ **2026-12 增补**：本次切换实际写入的**编排角色**（`"planner"` / `"executor"`）。缺省 = `planner`（老行为：请求缺这个字段 ⇒ 写主配置）；`executor` 只在请求也带了 `role:"executor"` 且编排器已启用时出现；老 core 不发此字段 ⇒ ack 形状与旧版逐位一致。见 §4「`role`」 |
| `message` | `ok:false` 时必填 | 可直接显示的原因 |

★ **同一提供商下的多模型**（2026-10-27 增补，同主版本内的纯增量）：请求可带可选
`model` 覆盖该提供商的模型名——这是「一个端点 + 一把密钥服务多个模型」的协议基础，
否则每加一个模型就得复制一整条提供商（连同重新录入密钥）。省略 ⇒ 沿用注册表里
已登记的名字（来自 `--model` 或启动环境 `ECDI_PROVIDER_<SAN>_MODEL`）；两者都为空
⇒ core 必须回 `ok:false`，**不得放行**：放行只会构造出请求体 `"model": ""`，端点侧
回一句无关的 400，把「模型名没传过来」这个根因埋掉。

★★ **`role`：把 `model` 请求按编排角色分流**（2026-12 增补，同主版本内的纯增量）：
双模型编排器下「运行期调整思考强度」必须能**单独**落到实施模型（Executor）上，
而 `model` 请求在此之前只有一个隐含目标（主配置 = 规划模型）。新增**可选**字段
`role`，语义：

| 请求里 `role` | 效果 |
|---|---|
| **省略** | 等价 `"planner"`（老 GUI 的行为逐位不变） |
| `"planner"` | 覆盖主配置（规划模型）——除 ack 可回显 `role` 外与旧行为一致 |
| `"executor"` | **仅编排器启用时合法**：只覆盖实施模型的配置与流，**不改当前激活模型、不改阶段**；若此刻正处于 `execute` 阶段，则同步把容量/输出上限/折叠与用量锚点对齐到新配置（阶段不变 ⇒ 不发 `orchestrator` 事件） |
| 其它值 | `ok:false` + `message`（不断流、不拒连——未来加角色不炸本版 GUI） |

- 编排器**未启用**时收到 `role:"executor"` ⇒ `ok:false` + `message`（不静默降级成 planner：
  那会让用户以为调了实施模型而实际改了规划模型）。
- `role` 的受理与排队规则**不变**（仅 `idle`、GUI 侧排队）：排队时必须**连角色一起记**，
  否则 running 期间对 Executor 的调整会在 `idle` 后变成一次 planner 切换。
- ★ 用户可见的必要性：实施阶段顶栏模型 chip 显示的是执行模型（§3.17 阶段事件即切换激活模型），
  若思考设置仍发无角色的 `model` 请求，会**既调不到执行模型、又把规划模型配置污染掉**。

★ 切换**不改 `state`**（控制面操作，同 §3.9）；**不丢对话历史**——agent loop 的
messages 原样带给新模型，这正是热切换的意义。

★★ **`context` / `maxOutput` 的「省略」与「0」是两种语义**（2026-10-27 增补）：
v4 起两个参数跟着**模型**走（同一提供商下 M1 标了 200K、M2 未标容量），所以

| 请求里 | core 的行为 |
|---|---|
| 字段**省略** | 沿用 core 现值（老 GUI 的行为，兼容保留） |
| 字段 = 正整数 | 以它为准（覆盖） |
| 字段 = **0** | **清零**：`usage.context` 不再下发、请求体不带 `max_tokens`（= 未知） |

为什么必须能表达 0：只有"省略"一种语义时，切到未标容量的模型会沿用上一个模型的
分母与输出上限 ⇒ GUI 拿 A 的容量除 B 的用量（百分比是假的）、请求体照旧发 A 的
`max_tokens`（端点可能直接 400）。两种失效都发生在用户看不见的地方。
⇒ core 侧 `wire.GuiMsg.Context/MaxOutput` 是 `*int64`（nil = 省略），GUI 侧
`ProtocolWriter::Model` **总是写**这两个字段。ack 的 `context` 同理要能回 0，
GUI 收到 0 必须落到 `ctxCapacity = 0`（显示 `—`），不得保留旧分母。

★★ **`thinkingStyle` / `thinkingEffort` 的三态**（2026-11-21 增补，同主版本内的纯增量）：
思考参数跟着**模型**走（同一家 M1 开 high、M2 关），语义是**字符串**而非数字，
所以「清零」只能靠空串表达：

| 请求里 | core 的行为 |
|---|---|
| 字段**省略**（`null` / 不存在） | 沿用该提供商注册表里的现值（老 GUI 的行为，兼容保留） |
| 字段 = **`""`** | **清零**：该模型不再发送任何思考参数（端点默认） |
| 字段 = 非空串 | 以它为准（覆盖） |

- `thinkingStyle` = 思考参数**协议风格**，决定请求体怎么写：`reasoning_effort`（写
  `"reasoning_effort": <effort>`，`off → "none"`、`on → "medium"`）· `thinking`
  （写 `"thinking": {"type":"enabled"|"disabled"}`）· `enable_thinking`（写布尔）。
  空串 = 什么字段都不写，完全交给端点默认。
- `thinkingEffort` = **开关或强度**：`off` / `on` / `low` / `medium` / `high`，或端点
  接受的任意自定义串（core 原样透传，不做白名单——那些值是端点的私事）。
- 两者**任一为空**即整体不发送：只有强度没有风格时，core 不知道该写哪个键，
  静默发一个猜测的键比不发更糟。
- ⇒ GUI 侧 `ProtocolWriter::Model` **总是写**这两个字段（与 `context`/`maxOutput` 的
  「总是写」同族）：切回「默认（不发送）」时必须能清掉 core 里留着的 `high`，
  否则用户看到 chip 写「默认」而请求体照旧带强度。ack 则相反——**非空才回显**，
  因为「字段缺席」与「空串」在 ack 侧都只意味着「当前没有要发的思考参数」。
- 为什么不做 `reasoning_effort` 的枚举校验：`none` / `minimal` / `xhigh` 这类的接受面
  逐端点不同（OpenAI o 系与各家兼容端点各有一套），core 只负责**搬运**，
  拒绝非法值会让「用自定义档试端点」这条路走不通。

### 3.12 `agent`（core → gui，v5 子代理生命周期）

**控制面消息，不是转录块**——它不进转录、没有 `block_end`、不占一个 `id` 空间（`id` 是代理 id，与块 id 互不干涉）。

```json
{"t":"agent","seq":7,"ts":"...","id":"a1","phase":"start","name":"explorer","parent_call":"b3","depth":1,"task":"读 PROTOCOL.md 里 agent 消息的定义","model":"deepseek-chat"}
{"t":"agent","seq":31,"ts":"...","id":"a1","phase":"end","ok":true,"summary":"协议 §3.12 已写清三字段","turns":3,"input":8123,"output":940,"elapsedMs":18420}
```

| 字段 | phase | 说明 |
|---|---|---|
| `id` | 两者 | 子代理 id，一份流内**唯一**（I12）。建议 `a1`/`a2`，与块 id 的 `b1` 分空间 |
| `phase` | 两者 | `start` / `end`，各恰好一次 |
| `name` | start | 显示名（GUI 代理卡的标题） |
| `parent_call` | start | 发起委派的 `tool_call` 块 id（与该子代理所有块的 `parent` 同值，I13 管） |
| `depth` | start | 深度，**固定为 1**（子代理不得再开子代理） |
| `task` | start | 委派任务的**原文**（权限门里展示过的同一段文字，不得事后改写） |
| `model` | start（可选） | 该子代理用的模型名，仅显示 |
| `ok` | end | 布尔；失败/取消也必须发 end（`ok:false` + `summary` 说明原因） |
| `summary` | end | 回给主代理的**同一段**结论文本（主代理的 `tool_result` 里就是它） |
| `turns` / `input` / `output` / `elapsedMs` | end | 子代理自己的轮数与 token 用量。★ **不进 `usage`**（§3.7）：`usage` 只描述根代理，否则上下文百分比会把子代理的账算进去 |

★ **为什么单独一条消息而不是复用 `state`**：`state` 是**全局**状态机，`PROTOCOL.md` 的「GUI 发送/停止只由 `state` 驱动」这条门控因此可以一个字都不改。子代理的状态是**展示用**信息，混进 `state` 会让「能不能发下一条 prompt」这种判断掺进一个与之无关的维度。

★ **本消息是可选的**：core 不声明 `caps` 里的 `"agents"` 就**不发**；老 GUI 收到则按 I5 忽略并计入 `unknownTypes`（不崩、不丢）。

### 3.13 `job`（core → gui，v6 后台任务生命周期）

**控制面消息**，与 `agent` 同族：不进转录块、没有 `block_end`；`id` 是作业 id（`j1` 起），
与块 id / 代理 id 分空间。v6 新增；core 在 `caps` 里声明 `"jobs"` 才会发。

```json
{"t":"job","seq":12,"ts":"...","id":"j1","phase":"start","command":"npm run dev","cwd":"D:/ws","call":"b7"}
{"t":"job","seq":31,"ts":"...","id":"j1","phase":"output","text":"ready in 312ms
","bytes":312,"dropped":0}
{"t":"job","seq":45,"ts":"...","id":"j1","phase":"end","status":"exited","exitCode":0,"durationMs":8123}
```

| 字段 | phase | 说明 |
|---|---|---|
| `id` | 全部 | 作业 id，一份流内**唯一**（I14）；建议 `j1`/`j2`，与 `b*`/`a*` 分空间 |
| `phase` | 全部 | `start` / `output` / `end`；首条必须是 `start`，`end` 恰好一次（I14） |
| `command` | start | 完整命令，**不截断**（与 `ask.detail.command` 是同一份文本） |
| `cwd` | start | 实际工作区根 |
| `call` | start | 发起它的 `tool_call` 块 id（必须已 `block_start`，I14 管） |
| `transcriptPath` | start / end | 可选，工作区相对路径（`/` 分隔），指向 core 落盘的完整 UTF-8 作业转录文件（如 `.ecdi/jobs/<session>/<id>.log`） |
| `text` | output | **新增**文本（非累计） |
| `bytes` | output | 该作业从 start 起累计产出的字节数 |
| `dropped` | output | 因 256KB 环形窗口溢出而丢弃的累计字节；0 = 没丢 |
| `status` | end | `exited` / `failed` / `killed` / `timeout` |
| `exitCode` | end | 进程退出码；`killed` / `timeout` 为 -1 |
| `durationMs` | end | 从 start 到进程结束的墙钟毫秒 |

★ `text` / `bytes` 的口径（§1.3）：core 已把进程输出（含 GBK 控制台）转成 UTF-8；
`text` 是转码后的**新增**文本，`bytes` / `dropped` 按转码后字节计。

★ **为什么是独立消息而不是 `block`**：作业跨轮存活，而块是「一条助手消息内的流式单元」
（I2/I6）。把作业塞进块会让块在 `block_end` 之后继续变（直接违反 I6），也会把
「一轮结束」与「作业结束」两个时刻混为一谈。

★ **I3 不豁免**：ask 未答期间 core 不得发任何消息（`usage` 除外）⇒ 后台输出在 ask
期间必须**缓冲**，答完后按序补发；GUI 不会在权限门后面收到作业消息。

★ **不静默丢**：窗口溢出必须带 `dropped` 计数，GUI 标题显示「丢弃 N 字节」。

### 3.14 `mcp`（core → gui，v6 状态更新，2026-11-07 增补）

**状态面消息**，与 `hello.mcp`（§3.1）同构但语义不同：`hello.mcp` 是**启动期快照**，
`mcp` 是「**当前**状态，权威覆盖」。**控制面消息**，不进转录块；何时发：
respawn 重注册成功、`notifications/tools/list_changed` 重拉成功、**工作区切换重发现**
（无论结果好坏——新工作区没配 MCP 也发）。载荷 = `hello.mcp` 的字段平铺到顶层：

```json
{"t":"mcp","seq":20,"ts":"...","source":"workspace","config":"D:/ws/mcp.json",
 "services":[{"name":"git","tools":2,"transport":"stdio"}],"failed":[],"disabled":0}
{"t":"mcp","seq":21,"ts":"...","services":[],"failed":[],"disabled":0}
```

| 字段 | 说明 |
|---|---|
| `source` / `config` / `problem` | 与 `hello.mcp` 同义（§3.1）；空 = 不发该字段 |
| `services` / `failed` | 与 `hello.mcp` 同义；**恒为数组**（可为空，不得为 `null`） |
| `disabled` | 与 `hello.mcp` 同义 |

★ **空载荷语义**：不带任何证据字段（`source`/`config`/`problem` 全空、`services`/`failed`
全空、`disabled`=0）⇒ 「现在没有 MCP」——GUI **收卡**（隐藏检视栏卡、副标去掉 MCP 段），
不得显示 0 服务的空卡。

★ **为什么是独立消息而不是改写 `hello.mcp`**：hello 是 seq 0 一次性握手的一部分，
改写历史违反快照语义；状态变化必须可见，但变化本身（重启/重拉/重发现）另走 `system`
块（结果事件）+ 本消息（状态覆盖），两者正交。

★ **线程纪律**：本消息可能从 hub 的后台 goroutine 发出（通知流回调），wire 层自带锁；
GUI 收到时可能处于任何 core 状态，处理它**不得**触碰转录块状态机。

### 3.15 `mode`（core → gui，确认，v7）

权限模式切换的确认，形态与 `model`（§3.11）/ `workspace`（§3.9）同族。**仅在 `idle` 受理**：
「等上一个完整输出完再切」的排队责任在 **GUI 侧**（running/waiting 时不得发出，`state` 回
`idle` 后才发）；core 对非 idle 到达的请求回 `ok:false` + `message`（与交错拒绝同规则）。

```json
{"t":"mode","seq":44,"ts":"...","id":"pm1","ok":true,"mode":"edit"}
{"t":"mode","seq":45,"ts":"...","id":"pm2","ok":false,"mode":"ask","message":"请求到达时状态是 running，权限模式切换只在 idle 受理"}
```

| 字段 | 必填 | 说明 |
|---|---|---|
| `id` | ✅ | 对应请求的 `id`，一份流内互不相同（**I15**） |
| `askId` | 可选 | 仅当由 `kind:"plan"` 的 `ask` 一键批准触发的轮内权限模式推送时携带，指向该 `ask` 的 `id`（此时 `mode` 可在 `running` 态发出） |
| `ok` | ✅ | 布尔 |
| `mode` | ✅ | 成功 = **已采用**的档；失败 = **当前仍在生效**的档（GUI 必须用它把本地状态对齐，不得猜测或沿用请求值） |
| `message` | `ok:false` 时必填 | 可直接显示的原因 |

★ **四档语义（v7 定义 `plan` / `ask` / `edit` / `auto`；未知值必须 `ok:false`，不得断流、不得拒连——未来加档不炸旧 GUI）**：

| 档 | `write_file` / `edit_file` | `run_command` | MCP / 其它工具 |
|---|---|---|---|
| `plan` | **裁表并硬拒**（不弹 ask、不执行） | **裁表并硬拒**（不弹 ask、不执行） | MCP **裁表并硬拒**；只读四件 / `todo_write` / `task` / 作业控制可用 |
| `ask`（默认） | 逐次过 ask 门 | 逐次过 ask 门 | 逐次过 ask 门 |
| `edit` | **自动放行**（工作区内且不在任何 `.git/` 段下） | 逐次过 ask 门 | 逐次过 ask 门 |
| `auto` | **自动放行**（工作区内且不在任何 `.git/` 段下） | **自动放行**（须 L1 沙盒就绪 + 工作区 `cwd` + 非删除/破坏性命令；否则回 ask 门） | 逐次过 ask 门 |

- ★ `plan` 档是**只读规划**：`toolDefs` 阶段即裁剪掉写工具、命令工具与 MCP 工具；若模型仍构造调用，运行期在 ask 门之前直接拒绝（即使配置了 `--allow-tools` 或 `--allow-readonly-commands` 亦同）。
- ★ `edit` / `auto` 档的 `.git/` 例外是**硬编码的**：路径解析失败（越界）或落在 `.git/` 下（逻辑路径 + 真实路径双重判定，含 Windows 尾点/尾空格归一）⇒ 回到 ask 门。
  `.git/` 被排除的理由是 hooks / config 可被写成可执行代码，那不是「改源码」授权覆盖的范围。
- ★ `auto` 档的**L1 沙盒硬前置**：启用 `--permission-mode=auto` 或运行期切到 `auto` 时，若 L1 沙盒未开启（`--sandbox=false`）或启动期自检失败，core **必须拒绝**（启动期 exit 2，运行期回 `ok:false` 并保留原档）。同时 `auto` 档对 `run_command` 施加删除/破坏性/越界词法护栏：命中删文件、清盘、`git clean/reset/push`、越界路径引用或嵌套壳混淆等操作**永远回到 ask 门**（诚实边界：词法护栏是合作性防线，真实 OS 隔离由 L1 沙盒与宿主环境承担）。MCP 工具不在本地 L1 命令沙盒内，**永远不**因 `auto` 自动放行。
- ★ `--allow-tools` 与只读命令白名单（core 侧 `--allow-readonly-commands`）**独立生效**（`plan` 档除外）：三者叠加时，`edit` 档永远不会放行命令，`auto` 档在 L1 未就绪或命中破坏性命令时同样回到 ask 门。
- ★ 切换**不改 `state`**、**不丢对话历史**、只影响**之后**发生的工具调用（正在进行的那一次
  已经过了门，不追溯）。
- ★ 审计：自动放行不新增协议消息（`tool_call` 块本身即留痕）；GUI 该在对应工具卡上标出
  「自动」——判据是「该卡之前没有与之配对的 `ask`」，不是「当时档位等于 edit」，
  否则 `.git/` 那条仍会被错误地标成自动。

### 3.16 `checkpoint`（★ v7 增补，2026-12-12）

core→gui 的回合级文件检查点控制面消息，`phase` ∈ {`created`, `rollback`}。**cap：core 必须声明 `"checkpoints"`**（§3.1）。

**`phase:"created"`**——一轮结束、`state` 回 `idle` 之前，若本轮至少有一次 `write_file` / `edit_file` 成功写入且被快照，core 发一条：

```json
{"t":"checkpoint","seq":17,"ts":"...","phase":"created","turn":1,"label":"请修改 app.cpp","files":[{"path":"src/app.cpp","status":"modified","added":2,"removed":1,"binary":false,"diff":"--- a/src/app.cpp\n+++ b/src/app.cpp\n..."}],"skipped":[{"path":"big.bin","reason":"原文件超过快照上限"}]}
```

| 字段 | 必填 | 说明 |
|---|---|---|
| `turn` | ✅ | 回合号，整数 `>= 1` |
| `label` | 可选 | 该轮用户输入的截断摘要 |
| `files` | ✅ | **非空**数组；每项 `path`（非空，工作区相对）、`status` ∈ {`modified`,`created`}、`added` / `removed`（整数）、`binary`（布尔）、`diff`（unified diff 文本） |
| `skipped` | 可选 | `[{path, reason}]`：本轮写过、但**未能快照**的文件（原文件 >2MB、是目录、读失败）。★ **跳过必须说出来**：这些文件回退时**不会**被恢复 |

**`phase:"rollback"`**——对 gui→core `checkpoint` 请求（§4）的确认：

| 字段 | 必填 | 说明 |
|---|---|---|
| `id` | ✅ | 与请求 `id` 一致；一份流内互不相同 |
| `ok` | ✅ | 布尔 |
| `message` | `ok:false` 时必填 | 可直接显示的原因 |
| `drifted` | 可选（`ok:false`） | 非空字符串数组：自检查点之后被**外部改动**过的文件。出现时 core **未改动磁盘**；GUI 须向用户明示「将覆盖当前内容」，用户确认后以 `force:true` 重发 |
| `turn` | `ok:true` 时必填 | 请求的目标回合，`>= 1` |
| `revertedTurns` | `ok:true` 时必填 | 非空整数数组（倒序：最新回合在前） |
| `restored` / `deleted` | `ok:true` 时出现 | 字符串数组：被恢复 / 被删除（本轮新建）的文件 |
| `skipped` | 可选（`ok:true`） | `[{path, reason}]`：被撤销回合中**未能快照**、因此**未被回退**的文件 |

`ok:true` 只能在 `idle` 态发出（回退会改工作区文件）。

★ **范围与边界（必须在 UI / 文档里说清）**：

- **只覆盖 `write_file` / `edit_file`** 的工作区内变更（不含 `.ecdi/checkpoints/`、`.ecdi/sessions/`）。`run_command` 的副作用（`gofmt`、构建产物、脚本生成文件）与 MCP 工具**不在范围内**——「撤销该轮及之后所有文件变更」仅指上述快照范围。
- **同回合多次写同一文件**只保留首写前快照（回退到本轮之前）。
- **工作区生命周期**：`workspace` 确认 `ok:true` 且路径**与当前不同**时，core 与 GUI **同时清空**检查点列表；确认到同一路径（含 `--resume` 的初始同步）则保留。
- **漂移检测与不可重做**：回退前 core 把磁盘当前内容的 SHA-256 与该轮写后哈希比对；有差异且请求未带 `force:true` ⇒ 拒绝（`ok:false` + `drifted`），不改磁盘。已回退的回合标记 `reverted`，**粘性、不可重做**。

### 3.17 `orchestrator`（★ v7 增补，2026-12-13）

core→gui 的双模型编排器阶段切换通知。**cap：core 必须声明 `"orchestrator"`**（§3.1）。

| 字段 | 必填 | 说明 |
|---|---|---|
| `phase` | ✅ | `"plan"`（规划/复核阶段）或 `"execute"`（实施阶段） |
| `provider` | ✅ | 当前阶段激活的提供商 ID（非空字符串） |
| `model` | ✅ | 当前阶段激活的模型名（非空字符串） |
| `context` | 可选 | 当前激活模型的上下文容量（非负整数；0 表示未知） |
| `maxOutput` | 可选 | 当前激活模型的输出上限（非负整数；0 表示未限制） |
| `handoffCount` | 可选 | 本回合累计阶段交接次数（非负整数） |
| `thinkingStyle` / `thinkingEffort` | 可选 | ★ **2026-12 增补**：本阶段激活模型**当前生效**的思考参数（与 §3.11 ack 同规则：**非空才发**，缺席 = 不发送思考参数）。仅供 GUI 让思考 chip 如实反映当前阶段，**不是**控制指令 |
| `reason` | 可选 | 切换原因摘要（如方案标题或 `request_replan` 原因） |

★ **2026-12 增补**：§3.1 `hello.orchestrator` 的 `planner` / `executor` 对象同样可带可选
`thinkingStyle` / `thinkingEffort`（非空才发）。理由与上表同一行：思考 chip 显示的强度必须是
core **实际会发**的东西，不能靠 GUI 拿本地配置猜——编排器两侧的强度可以互不相同（甚至同一个
模型担任两个角色），猜错的那一侧用户永远看不见。

### 3.18 `memories`（core → gui，v7 增补）

**状态面消息**，与 `hello.memories`（§3.1）同构，语义为「**当前**工作区记忆权威覆盖」。**控制面消息**，不进转录块；在工作区切换、记忆工具写入/删除或检查点回滚触及记忆文件时由 core 下发，GUI 收到后即以 `items` 重建右栏记忆卡与 HUD 计数。

```json
{"t":"memories","seq":18,"ts":"...","items":[{"name":"AGENTS.md","rel_path":"AGENTS.md","source":"repo","kind":"repo","readonly":true,"bytes":1616,"tokens":404,"skipped":false}]}
```

- `items` 必为数组（无记忆时为空数组 `[]`，GUI 收到后隐藏记忆卡）。
- 每项必带非空字符串 `name`，可选带 `rel_path`、`source`（`"repo"` / `"workspace"`）、`kind`（`"repo"` / `"index"` / `"legacy"` / `"topic"`）、`readonly`、`type`、`summary`、`stale`、`bytes`、`tokens`、`skipped`、`skip_reason`。

### 3.19 `timer`（core → gui，v7 增补一次性会话定时器）

**控制面消息**，与 `job` 同族：不进转录块、没有 `block_end`；`id` 是定时器 id（`t1` 起），与块 id / 代理 id / 作业 id 分空间。仅在会话内存存活（会话退出/冻结时全部取消），由 `hello.caps` 中的 `"timers"` 声明。

```json
{"t":"timer","seq":12,"ts":"...","id":"t1","phase":"create","delaySeconds":60,"fireAt":"2026-12-15T12:35:00Z","label":"检查构建","prompt":"检查后台构建状态","call":"b7"}
{"t":"timer","seq":31,"ts":"...","id":"t1","phase":"fire","firedAt":"2026-12-15T12:35:00Z"}
{"t":"timer","seq":32,"ts":"...","id":"t1","phase":"cancel","reason":"user"}
```

- `phase` ∈ `create` / `fire` / `cancel`；`create` 必带正整数 `delaySeconds` 与非空 `prompt`；`fire` / `cancel` 为终态（每 `id` 至多一次）。
- 到期后 core 在 `idle` 时自动注入带 `[定时触发 <id>]` 前缀的 `prompt` 唤醒 Agent；若到期时正处于 `running`/`waiting`，排队至 `idle` 后触发（不违反 I3）。

## 4. gui → core 消息

| `t` | 载荷 | 何时发 |
|---|---|---|
| `hello` | `protocol`、`gui` | 收到 core 的 `hello` 之后，`seq` 0 |
| `prompt` | `client_id`、`text`、`images?` | 用户提交输入（仅 `idle` 时合法）；`images` 为可选工作区相对路径数组（最多 4 张，无图省略）。GUI 立即显示临时气泡，core 校验并加载图片后用同 `client_id` 回显（加载失败则通过带 `client_id` 的 `error` 拒绝） |
| `cancel` | — | 用户点停止（`running` 时合法；`waiting` 时应改发 `answer`） |
| `answer` | `id`、`choice`、`choices?`、`text?` | 回答一个未决 `ask`（`clarify` 多选/自定义时可附 `choices` 字符串数组与 `text` 补充文本） |
| `workspace` | `request_id`、`path` | 请求切换工作区（仅 `idle` 时合法） |
| `model` | `id`、`provider`、`model?`、`context?`、`maxOutput?`、`thinkingStyle?`、`thinkingEffort?`、`role?` | ★ **v4**：请求切换提供商/模型（仅 `idle` 时合法；GUI 在 running/waiting 时**排队**，`idle` 后才发——「等上一个完整输出完」在 GUI 侧兑现）。`provider` = 提供商 id；`model`/`context`/`maxOutput` 可选。★ 2026-11-21：`thinkingStyle`/`thinkingEffort` 可选，**空串 = 清零**（见 §3.11「三态」）。★ 2026-12：`role` 可选 ∈ `planner` / `executor`（缺省 = planner），决定这次切换落在哪个编排角色上；`executor` 仅在编排器启用时合法，否则 `ok:false`（见 §3.11「`role`」）。**cap：core 必须声明 `"model"`**，未声明的 core 收到此消息按 I5 忽略并记录 |
| `mode` | `id`、`mode` | ★ **v7**：请求切换权限模式（仅 `idle` 时合法；GUI 排队，规则同 `model`）。`mode` ∈ `plan` / `ask` / `edit` / `auto`；未知值或前置条件不满足（如 `auto` 缺 L1 沙盒）由 core 回 `ok:false`（§3.15），**不是**拒连。**cap：core 必须声明 `"permission"`**，未声明的 core 收到此消息按 I5 忽略并记录 |
| `checkpoint` | `id`、`action`、`turn`、`force?` | ★ **v7 增补**：请求回合级文件回退（仅 `idle` 时合法）。`action:"rollback"`，`turn` 为目标回合号（`>= 1`），按栈序倒序撤销第 `turn` 轮及之后所有未撤销回合的 `write_file` / `edit_file` 文件变更（**不含** `run_command` / MCP 副作用，§3.16）。`force:true` 可选：跳过漂移检测、覆盖被外部改动过的文件（仅在用户看过 `drifted` 提示并确认后发）。**cap：core 必须声明 `"checkpoints"`**，未声明的 core 收到此消息按 I5 忽略并记录 |
| `mcp_reload` | `id?` | 请求 core 按当前工作区/全局配置重新发现并加载 MCP 服务（仅 `idle` 且无未决 `workspace` 请求时受理；core 以权威 `t:"mcp"` 状态消息 + `[MCP]` `system` 块响应） |
| `timer_cancel` | `id` | 请求取消一个未触发的会话定时器（任何状态均可发；core 取消后回 `t:"timer"` `phase:"cancel"` `reason:"user"`） |
| `job_kill` | `id` | 请求终止一个正在运行的后台作业（任何状态均可发；core 整树终止后回 `t:"job"` `phase:"end"` `status:"killed"`） |
| `bye` | — | GUI 即将关闭，请 core 退出 |

```json
{"t":"hello","seq":0,"protocol":3,"gui":"0.0.1"}
{"t":"workspace","seq":1,"request_id":"w1","path":"D:/work/project"}
{"t":"prompt","seq":2,"client_id":"p1","text":"帮我看看 README"}
{"t":"model","seq":3,"id":"m1","provider":"zhipu","model":"glm-4.5-air","context":128000,"maxOutput":8192}
{"t":"model","seq":4,"id":"m2","provider":"unisound","model":"u2-flash","thinkingStyle":"reasoning_effort","thinkingEffort":"low","role":"executor"}
{"t":"answer","seq":4,"id":"q1","choice":"allow"}
{"t":"cancel","seq":5}
{"t":"bye","seq":6}
```

**GUI 可以先显示本地待确认用户气泡，但不拥有规范转录块。** `prompt` 必须带唯一 `client_id`；GUI 提交后立即显示临时 `kind:"user"` 气泡。core 接受后必须以同一 `client_id` 回显唯一的 `kind:"user"` `block_start`（及对应 `block_end`）；GUI 将临时气泡按 id 原位确认，不得再插入第二块。规范转录仍由 core 输出。

**三种失败路径必须分别可判**（v3 补严——原草案只写了「标为失败」，没说靠什么判定）：

| 触发 | core 的行为 | GUI 的行为 |
|---|---|---|
| core **主动拒绝**该 `prompt` | 回 `fatal:false` 的 `error` 且带该 `client_id`（§3.8） | 该气泡标失败；其余气泡不受影响 |
| core **断开**（`bye` / EOF / `fatal:true`）且尚未回显 | 无需额外消息 | 所有未确认气泡标失败 |
| core **静默不回**（既不回显也不报错） | ——违反本契约 | 不得自动重发（重发会产生第二个 `client_id`，等于放开重复提交）；保持待确认并显式提示 |

**竞争规则**：`workspace` 切换请求未决时，GUI 必须**禁用发送**（不得同时发起 `prompt`）；core 在未决期间收到 `prompt` 或第二个 `workspace` 属于**交错操作，必须拒绝**（规则与响应形态见 §3.9）。

---

## 5. 不变量

| # | 内容 | 违反时的可见症状 |
|---|---|---|
| **I1** | 一个 `id` 的 `block_start` / `block_end` **各恰好一次**，且 end 在 start 之后 | 卡片重复或永远转圈 |
| **I2** | 一个块的 `delta` 只能落在它的 start 与 end **之间** | 文本落到错误的卡片 |
| **I3** | 发出 `ask` 之后、收到 `answer` 之前，core **不得再发任何消息**（`usage` 除外）；`state=waiting` 是 `ask` 的**伴随消息**，必须紧随其后；**未决 `ask` 至多一个**。★ 夹具里 `answer` 是隐含的（§8.3）⇒ **可机检形式** = 「`ask` 后必须紧跟 `state=waiting`；在 `state` 回到 `running` 之前不得再发 `ask`」 | 权限门叠层 / 死锁 |
| **I4** | `seq` 每方向严格递增**且连续**（新会话首条从 0 起，`--resume` 从 `lastSeq+1` 续）；出现缺口 ⇒ **GUI 必须显式提示"消息丢失"**，不得静默继续 | 静默丢帧——本项目最想抓的失败 |
| **I5** | 未知 `t` / 未知字段被忽略并记录 | 崩溃 |
| **I6** | `block_end` 之后该块**只读** | 重放与实时两条路径行为不一致 |
| **I7** | `tool_result` 必须带 `for`，指向一个已存在的 `tool_call` id | 结果卡片挂不上调用卡片 |
| **I8** | 未知 `kind`（含**缺失** `kind`）必须**中性渲染 + 显式提示**：① 不得伪装成有语义的形态（工具卡 / 权限门）；② 正文**不得丢弃**；③ 必须计入读数。★ `reasoning` **不在**本条管辖内——它是 §3.3 的已知值，有专门的渲染形态（§7） | 思维链被当成「正在等的工具结果」，或未知内容被静默吞掉 |
| **I9** | ★ **v3**：`kind:"user"` 的 `block_start` 必须带**非空 `client_id`**，且一份流内所有 `client_id` **互不相同**（GUI 临时气泡按它原位确认；重复 ⇒ 气泡归属歧义）；若带 `images`，必须是**非空字符串数组且至多 4 项** | 气泡重复插入 / 确认错位 |
| **I10** | ★ **v3**：`workspace` 响应必须带 **`request_id`**、布尔 `ok`、`path`；`ok:false` 时必须带 **`message`**；一份流内 `request_id` 必须**互不相同**（一次一个未决，§3.9） | 失败切换被误当成成功 / 响应与请求错位 |

| **I11** | ★ **v4**：`model` 请求（gui→core）与确认（core→gui）的 `id` 一份流内**互不相同**；请求**仅 `idle` 合法**（GUI 排队兑现「等上一个完整输出完」）；确认 `ok:false` 必带 `message`；成功确认的 `provider`/`model`/`context`/`maxOutput` 是 core **实际采用**的值（不是请求原文的回显）；★ 2026-11-21：`thinkingStyle`/`thinkingEffort` 出现时**必须是字符串**（可缺席 = 当前没有要发的思考参数，缺席 ≠ 空串：空串在**请求**侧是「清零」，在**确认**侧只会被省掉）；★ 2026-12：请求与确认的 `role` 若出现必须是 `"planner"` / `"executor"`，`role:"executor"` 仅在编排器启用时合法（否则确认 `ok:false`），确认回的 `role` 是**实际写入**的角色 | 切换错位 / 悄悄换错模型 / 半途掐断正在输出的轮 / 调了规划模型却以为调了实施模型 |
| **I12** | ★ **v5**：`agent` 的 `id` 一份流内**唯一**；`phase` ∈ {`start`,`end`}，两者各**恰好一次**；`phase=start` 必须**先于**任何携带该 `agent` 的 `block_start` / `ask`；`phase=end` **之后**不得再出现该 `agent` 的任何块或 `ask` | 子代理的行挂在一个不存在的代理上 / 代理结束后还在吐内容（界面上是幽灵缩进行，谁也说不清它属于谁） |
| **I13** | ★ **v5**：带 `parent` 的块**必须同时带 `agent`**，且 `parent` 必须指向一个**已存在的 `tool_call` 块**、且该块**属于父代理**（深度固定 1 ⇒ 子代理的父一定是根代理 ⇒ 那个 `tool_call` 不得带 `agent`） | 子代理的行挂到错误的委派下面 / 归属竖线画到别人的调用上 |
| **I14** | ★ **v6**：`job` 的 `id` 一份流内**唯一**；首条必须是 `phase:"start"`；`output`/`end` 只能在 start 之后；`end` **恰好一次**，之后不得再有该 id 的任何消息；`phase` ∈ {`start`,`output`,`end`}；`start` 必须带 `command`/`cwd`，且 `call` 指向一个**已 `block_start` 的 `tool_call`** | 作业输出挂到不存在的作业上 / 作业结束后还在吐内容（界面上是永不结束的后台卡） |
| **I15** | ★ **v7**：`mode` 请求（gui→core）与确认（core→gui）的 `id` 一份流内**互不相同**；常规请求**仅 `idle` 合法**（GUI 排队兑现「等上一个完整输出完」）；若带 `askId`（方案一键批准推送），仅可在 `running` 态紧随对应 `kind:"plan"` 的 `ask` 之后发出且每个 `askId` 至多一次；`mode` ∈ {`plan`,`ask`,`edit`,`auto`}，未知值 ⇒ 确认 `ok:false`（不得断流、不得拒连）；确认 `ok` 必须是布尔，`ok:false` 必带非空 `message`；成功确认的 `mode` 是 core **实际采用**的档 | 档位错位（界面显示 edit/auto、实际仍是 ask）或反之——后者意味着**未确认就自动写盘或执行**，是本协议里唯一会让「一次点击」改写文件而不留问句的路径 |
| **I16** | ★ **v7 增补**：**core→gui** 的 `checkpoint` 消息（gui→core 请求带 `action:"rollback"` + `turn`、不带 `phase`，不在本条管辖内）`phase` ∈ {`created`, `rollback`}。`phase:"created"` 必带 `turn >= 1` 与非空 `files` 数组（每项含非空 `path` 与 `status` ∈ {`modified`,`created`,`deleted`}），可选 `skipped` 必须是 `[{path, reason}]`（均为非空字符串）；`phase:"rollback"` 必带流内唯一非空 `id` 与布尔 `ok`，`ok:false` 必带非空 `message`，`ok:true` 仅可在 `idle` 态发出且必带 `turn >= 1` 与非空整数数组 `revertedTurns` | 检查点与实际磁盘状态脱节、或非 idle 时修改工作区文件 |
| **I17** | ★ **v7 增补**：`orchestrator` 消息必带 `phase` ∈ {`plan`, `execute`} 与非空字符串 `provider`、`model`；若携带 `context` / `maxOutput` / `handoffCount`，必须为非负整数；若携带 `thinkingStyle` / `thinkingEffort`，必须是字符串 | 界面阶段指示与实际激活模型/上下文分母错位 |
| **I18** | ★ **v7 增补（2026-12-15）**：`timer` 控制面消息——`id` 必为非空字符串，`create` 每个 id **至多一次**；`create` 必带正整数 `delaySeconds` 与非空 `prompt`，可选 `call` 必须指向一个**已 `block_start` 的 `tool_call`**；`phase` ∈ {`create`,`fire`,`cancel`}，`fire`/`cancel` 只能在对应 `create` 之后且每 id **至多一次终态**；`cancel` 的 `reason` ∈ {`tool`,`user`,`session_closed`}；每个已 `create` 的定时器**必须**以 `fire` 或 `cancel` 收尾 | 定时器状态与 core 实际调度脱节（界面上是永不触发 / 永不结束的定时行，或取消后仍触发） |

> ★ **I9 / I10 / I12 / I13 / I14 / I15 / I16 / I17 / I18 的适用范围**：按 `hello.protocol` 分流——I9/I10 只约束 `>= 3`，I12/I13 只约束 `>= 5`，I14 只约束 `>= 6`，I15/I16/I17/I18 只约束 `>= 7`。v1/v2/v3/v4 夹具**早于**
> `client_id` / `workspace` / `agent` / `job` / `mode` 存在，对它们施加这些义务就是把历史记录判成违规。`validate.py` 按 `hello.protocol` 分流，不是按文件名或目录名。

> **I4 是本项目的核心评估钩子**：`Application::PostToUi` 的乱序/丢失只有靠它才看得见。

---

## 6. 状态机

```
        hello
          │
          ▼
       ┌──────┐  prompt   ┌─────────┐
       │ idle │──────────▶│ running │
       └──────┘           └────┬────┘
          ▲                    │  ▲
          │ block_end(all)     │  │ answer
          │                    ▼  │
          │              ┌──────────┐
          └──────────────│ waiting  │
                         └──────────┘
   running ──cancel──▶ cancelled ──▶ idle
   任意状态 ──fatal error──▶ error ──▶ 进程退出
```

GUI 侧对 `prompt` / `cancel` / `workspace` 的按钮使能**只由 `state` 驱动**（不要自己推测）。

★ **「使能」有两个断言，必须分别兑现**（2026-10-14 补）：
① **位**——按钮的 enabled 状态按上表翻转（`idle` ⇒ 发送可用 / `running`·`waiting` ⇒ 发送不可用）；
② **边界**——禁用后**点击不得到达**（不是「到了再忽略」）。

②**不能由 ① 推出**：两者是**独立的两段代码**（使能位是应用侧 `SetEnabled`，命中门控是
`Widget::HitTest` 的 `if (!IsEnabled()) return nullptr;`）⇒ 必须单独取证。
本仓库的取证方式 = `harness_gui --hit-probe`（在**同一点**上做 `as-is` / `off-point` /
`forced-enabled` / `forced-disabled` 四组受控对照，观测 `HitTest` 返回值 + 发送回调是否被进入；
**不注入系统输入**）。实测结论见 `docs/ecdi-capability-requests.md` 的 `REQ-04` 边界取证节。

★ 一条易混事实：控件禁用时 `HitTest` **不返回 `nullptr`**，而是**跳过该控件、回落到祖先**
（通常是 `RootWidget`，其命中区覆盖整个客户区）⇒ 「命中者不是该按钮」与「命中 `nullptr`」
是两种不同读数，别混为一谈。

---

## 7. 渲染映射（v3）

| `kind` | v3 渲染 | 用到的 ECDI 能力 |
|---|---|---|
| `user` | 右对齐、次要底色的一行文本 | `Label` / `Panel` |
| `assistant` | 纯文本，保留换行 | `Label` |
| `reasoning` | ★ **默认收起**的折叠块：标题 = `﹀ 思考中`（推理中）/ `﹀ 已完成`（已结束），带可选 token 副标；**点击标题展开，箭头翻转为 `︿`**（再点回到 `﹀`） | `CollapsiblePanel` + `Button`（与工具卡同机制） |
| `tool_call` | **可折叠卡片**，默认折叠；标题 = `name`，展开体 = `args` 美化 | `CollapsiblePanel` |
| `tool_result` | 可折叠卡片，标题 = `ok ? 成功 : 失败` + `summary` | `CollapsiblePanel` |
| `system` / `error` | 弱化色、居中 | `Label` |
| ★ **未知 `kind`**（含**缺失** `kind`） | **中性气泡**：琥珀描边 + 显式前缀 `[未知 kind: xxx]`，正文原样保留 | `Label` / `Panel` |
| ★ **待确认 `user` 气泡**（v3） | 与已确认 `user` 气泡**同位置同形状**，只多一个弱化后缀 `· 发送中`；**不是**第二个转录块 | `Label` / `Panel` |
| ★ **失败 `user` 气泡**（v3） | 同上，后缀改 `· 未确认`，描边转为错误色；**不进入**规范转录，重放时不存在 | `Label` / `Panel` |

★ **两个 v3 渲染态为什么必须规定**：它们是「后端已存在但视图看不见」的反面——`client_id` 的价值
全在「这一条到底是发出去了还是没发出去」这个可见差别上。不规定形态 ⇒ 各实现各自发明，
而用户看到的将是「有个气泡，不知道发没发」。

#### 子代理行（v5 新增，2026-11-04）

**一句话**：子代理的块**与根代理同 kind 同渲染**，只是整行**左缩进**并在缩进区带上**归属竖线**。

| 元素 | 规格 |
|---|---|
| 缩进 | 每层 `24px`（深度固定 1 ⇒ 实际 24px）；只减**行内可用宽**，行根 x 右移同值 |
| 归属竖线 | 缩进区左缘 2px，弱化色（`kLine` 一档），**只画该代理的行区间**——不贯穿无关行 |
| 折行与测量 | **不改变**任何测量/断行路径：缩进只改「这一行有多宽」，文本测量函数、wrap 缓存、表格列宽一概不动 |
| `task` 卡标题 | `› task · 子代理 <name> · 运行中 / 完成 / 失败 · N 轮`（状态取自 `agent` 消息，不取自猜测） |
| 折叠 | 与根代理一致：`reasoning` / 工具卡默认收起。**缩进不改变折叠语义** |
| 检视栏「代理」卡 | 每个代理一行：`name · 状态 · N 轮 · N.N 秒`；点击 → 滚动到该代理首行 |
| 状态胶囊 | 并行时追加 `· N 个代理`；`N = 1` 时也显示（用户要能看出「现在有子代理在干活」） |

★ **为什么是「平铺 + 缩进」而不是「卡片内嵌套」**（2026-11-04）：`CollapsiblePanel` 的展开体当前只承载一个
文本控件，把子行塞进父卡片等于重写折叠体容器；而布局本来就是**按行顺序累加 y**，给每行加个 `indent`
只改宽度输入，复杂度不变。代价是「子行在视觉上属于那张卡」得靠竖线表达，而不是靠父子控件关系——
这笔账是划算的：**不改容器结构 = 不碰断行与表格那两条已经被基线钉住的路径**。

★ **缩进遇到 ECDI 能力缺口时**（例如需要「只重排某个子树」而框架没有该入口）：**登记需求并给受控对照**，
不在本阶段顺手改框架——本仓库的铁律。

#### `ask` 提案卡（v5 新增，2026-11-05）

**一句话**：`ask` 带 `detail` 时，问句下方的展开体**默认展开**渲染结构化提案——
审批时刻必须看得见将要发生的事；无 `detail` 的 `ask` 渲染与 v4 逐位一致。

| 元素 | 规格 |
|---|---|
| 展开体 | `detail.diff` 逐行渲染：**等宽字体、一行一控件、不折行**（裁剪保对齐——diff 的缩进就是语义） |
| 配色 | `+` 行 = ok 色 · `-` 行 = error 色 · `@@` / `---` / `+++` 头行 = 弱化色 · 上下文行 = 正文色 |
| `run_command` | 键值行：`command`（完整不截断）/ `cwd` / `timeoutSeconds`，末行 `note`（弱化色） |
| `task` | 键值行：`task` 全文 / `tools` / `maxTurns` / `timeoutSeconds` |
| `mcp`（2026-11-06 增补） | 键值行：`服务  <server>`（弱化色）/ `工具  <toolName>`（正文色）/ 逐键一行 `参数  <k> = <v>`（正文色；空参数 = 一行「参数（无）」弱化色）。同一行键值形态，等宽不折行 |
| 回答态 | 展开体**不随回答隐藏**（审计痕迹），只禁用按钮——同 `ApplyAnsweredLook` 单点 |
| 回落 | `detail` 缺失/非对象/`tool` 未知 ⇒ 只渲染问句文本（= v4 行为），不得崩、不得空卡 |

#### MCP 状态（v6 增补，2026-11-06；t:"mcp" 跟手 2026-11-07）

**一句话**：`hello.mcp` 是只读展示数据——会话头给计数、检视栏给明细、失败另发
`system` 块。它**不改变**工具行为，也不替代 `caps.mcp`。★ 2026-11-07 起，运行期
状态变化（respawn 重注册 / `list_changed` 重拉 / 工作区重发现 / `mcp_reload` 热重载）以 `t:"mcp"`（§3.14）
**权威覆盖**这份展示：卡片与副标以最近一次收到的（`hello.mcp` 或 `mcp`）为准；
空载荷收卡。

| 元素 | 规格 |
|---|---|
| 会话头副标 | `MCP <N> 个服务 / <M> 个工具`；有失败追加 `（<K> 个失败）`，否则有禁用追加 `（<K> 个禁用）`；`problem` 非空显示 `MCP 配置错误`。**缺 `hello.mcp` 时整段不出现**（不得显示 0 服务）；收到空载荷 `t:"mcp"` 后整段同样消失 |
| 检视栏「MCP」卡 | 默认隐藏，`hello.mcp` 或非空 `t:"mcp"` 在场时显形。行序：`配置 · <来源>`（弱化）→ `problem` 的 `✗ 配置错误`（错误色）→ 每个成功服务 `<name> · <N> 工具`（正文；远程为 `<name> · http/sse · <N> 工具`）→ 每个失败服务 `✗ <name> · 启动失败`（错误色）→ `<K> 个服务已禁用`（弱化）→ 读到了配置但无可用项时 `（无可用服务）`（弱化） |
| 失败/配置错误 | core 在 `hello` 之后逐条发 `kind:"system"` 块：`[MCP] 服务 <name> 启动失败：<error>（本次未启用）`、`[MCP] 配置错误：<problem>`。与运行期死亡通告同形态；**成功不发**（不往转录里塞例行成功行）。★ 工作区重发现的结果**发**（见 §3.14）——它是「换了项目」这个用户动作的直接后果，必须可见 |
| 信息边界 | GUI **不**扫 `mcp.json`、不猜服务名/工具名；`failed[].error` 原样透出，GUI 不解析、不编造 |

★ **为什么失败既要 `hello.mcp.failed` 又要 `system` 块**：前者是**状态**（卡片里一直看得见），
后者是**事件**（用户模式默认界面可见、可进 journal）。只有其一，要么状态不可追溯，要么失败
只在某个被收起的卡片里。

#### 后台作业卡（v6 新增，2026-11-05）

**一句话**：`job` 状态**贴在发起它的 `run_command` tool_call 行**上（同一张工具卡，不新建行、
不占块 id），随作业更新到 `end`。★ 这是落地形态；初稿写的"独立作业行 + `⏵` 标题"没有实现
（GUI 重建按 timeline 重放，新行类型要连带改 parity/session 探针，收益不抵风险）。

| 元素 | 规格 |
|---|---|
| 挂点 | 作业卡 = 那次 `run_command` 的工具卡。`start.call` 指向的 tool_call 块**已存在**（I14 管） |
| 标题 | `› run_command · 后台 j1 · 运行中 / 已完成 / 失败 / 已终止 / 超时`（后缀；状态只取自 `end.status`，不猜） |
| 正文 | 工具参数 + `── 后台 j1 · <状态> · 输出 <N> ──` + 尾部输出（GUI 侧尾窗 64KB；空则「（暂无输出）」） |
| `dropped>0` | 正文 header 追加 `· 已丢弃 N`（不静默） |
| 重建 | journal 的 `job` 消息填 `jobsByCall`；`MaterializeOne` 与实时路径走**同一个**标题/正文函数 |
| `output`/`end` 无 `start` | 记一条通知行并忽略（不建孤儿卡） |
| 未知 `phase` | 记一条通知行并忽略；不崩溃 |

#### `reasoning` 的渲染形态（v2 新增，2026-10-14 用户定调）

**交互**：默认**不渲染正文**，只显示一行标题；标题可点，点开后箭头**从朝下变朝上**。

| 状态 | 箭头 | 标题文本 |
|---|---|---|
| 推理中（未 `block_end`） | `﹀` | `思考中` |
| 已结束（已 `block_end`） | `﹀` | **`已完成`** |
| 展开后（两种状态通用） | `︿` | 同左（文本不变，只翻箭头） |

★ **箭头字形（2026-10-14，用户指定）**：用户嫌 `▼`/`▲` **难看**，要求「类似于 `<` 尖括号
这种……**向下的尖括号和向上的尖括号**的样子，但是要**钝角**，大概 **120°** 的样子」，
随后**直接给出字形**：**`﹀`(U+FE40) / `︿`(U+FE3F)**。
实测（修正量具后，见下）：**134.5° / 135.7°**，细笔画，上下仅差 **1.2°**。

★★ **我此前两次把角度测反了，根因 = 量具公式符号错误**（记此以免重犯）：
- 首版公式写成 `acos((k²-1)/(k²+1))`，**正确应为 `acos((1-k²)/(1+k²))`**
  ⇒ 每个读数都被**镜像**为 `180° - 真值`。
- 后果一：我断言「`▼` 本来就是 118°、角度已达标，难看是因为实心」——**错**，
  它其实是 **62.0°（锐角）**。
- 后果二：我据此换上的 `∨`/`∧`，我说 127.7°/131.4°——**错**，其实是 **53.1°/49.1°（锐角）**。
  ⇒ 用户要的是**钝角**，我给的却是**锐角**，**方向完全反了**。
- ★★ **教训（本项目最该记的一条）**：**测量函数本身是仪器，未校准的仪器会给出自信的错数**。
  修正版**先喂解析式已知角度**的合成 V 形做校准（60/90/110/120/130/150，误差 ≤1.4°），
  通过后才测真实字形。**不校准就不报数。**（同族：条 76「量具不校准则判据无效」。）
- ★ 附带一条：多字节字面量**不得凭记忆手写**。我第一版把 `﹀` 的字节写成 `EF B8 80`
  （实为 `EF B9 80`，`EF B8 80` 是 U+FE00）⇒ 一律用 `chr(cp).encode('utf-8')` **程序化反查**。

★ **字形可用性是实测的，不是按名字猜的**（同一次取证）：`⌄`(U+2304) / `⯆`(U+2BC6) /
`〈`(U+2329) 等在当前字体**缺字**。★ 这条很关键：缺字会被 Windows **静默字体链接**到别的
face ⇒ 字重与基线与旁边文字对不上，**比原样更难看**。⇒ 选字形必须**实测存在性**。

★ **只有两态、一个标签位**（用户口径逐字：「默认应当不渲染，显示『思考中』这几个字，
加一个**向下的不带柄的箭头**，点击展开后箭头变为**朝上**的」）。
- **不带柄** ⇒ 不用 `⯆`/`⌄` 一类带柄字形；也不用工具卡那套 `▸`（那是**收起**态实心右三角）。
- 箭头**只由展开态决定**，与块是否结束无关。

★ **已结束为什么改文案（2026-10-14 用户裁决）**：用户答复「**块结束显示已完成**」。
理由与修掉 `等待结果` 占位标题同源——**流式态文案用在已结束的块上会失真**。
⇒ 文案随 `block_end` 从 `思考中` 变 `已完成`；**箭头不变**（仍是 `▼`，因为仍是收起态）。

★ **token 副标（v2 新增）**：`block_end.tokens` 存在时，标题追加 ` · N tokens`
（如 `▼ 已完成 · 1843 tokens`）；**不存在时不显示**，且**不得**用字符数冒充。

★ **收起 ≠ 不接收**：core 照常流式发完整思维链，GUI 全程接收并入账；收起只影响**渲染**。
★ **折叠态仍会测量**（A-2 结论）：收起时 `CollapsiblePanel` 的内容仍被布局测量一次
（ECDI 的 C29-10 缓存使其**不逐帧**重建）——这是**已知且有意的**，不是缺陷。

> ★ **实施期自伤（已撤回，记此以免重犯）**：我一度把「已结束」做成 **`▶ 思考过程`**
> （连**箭头**一起换掉），理由是"已结束还写思考中会失真"。
> **截图暴露代价**：绝大多数块都已结束 ⇒ 屏幕几乎全是 `▶`，而用户要的是**向下**箭头
> ⇒ **实际呈现违背了明确给出的规格**。用户随后裁决 = **只改文案、不改箭头**。
> ⇒ **纪律**：用户给了可见形态的具体规格时，**不要擅自替换**；有异议**提出来问**。


★ **未知 `kind` 的处置（2026-10-13 补，实测驱动）**：本节规则**仍然有效**——`reasoning`
成为一等公民**不会**取消它。§3.3 现在列七个值，而**其它**任何不在表里的值（`thinking` /
`analysis` / 拼错的名字 / **缺失字段**）依旧走这条中性路径。

⇒ 处置 = **中性渲染 + 显式提示 + 记账**（三者缺一不可）：
① 渲染不得**伪装成有语义的形态**（工具卡 / 权限门 / **`reasoning` 的折叠块**）；
② 正文**不得丢弃**（I5 的前向兼容精神是「忽略并记录」，不是「拒绝」）；
③ 计入摘要 `unknownKinds` 并在 GUI 协议健康里单列。
`validate.py` 对未知 / 缺失 `kind` 记 **note**（不判违规）。详见 `docs/ecdi-capability-requests.md` §2。

> ✅ **协议 v2 已落地（2026-10-14）**：思维链取得一等公民位置（`kind:"reasoning"`，§3.3）+
> 新不变量 **I8**（未知 `kind` 必须中性渲染）+ §7 的渲染形态（**默认收起，点击展开，箭头翻转**）
> + `hello.context`（上下文百分比的分母）+ `block_end.tokens`（思维链 token 副标）。
> 这是本项目**第一次由协议驱动的版本升级**（v1 → v2）。
> ⬜ **仍未定**：`usage.context`（按轮覆盖容量——同一会话切模型时才有用）——
> 先用 `fixtures/cot/` 取读数再定，**不预先发明字段**（§9：同一主版本内只增不改）。


- 转录容器 = `ScrollView` + `ListLayout`（Phase 25 的布局正好是这个形状）。
- 流式指示：`running` 且最后一块未 `block_end` 时显示；用 `AnimationManager` 或不确定态 `ProgressBar`。

---

## 8. 回放（「假」的部分）

### 8.1 夹具是什么

**一份夹具 = 一段 core→gui 的规范消息流**。GUI→core 请求不写入夹具；core 对已接受 prompt 的用户块是规范记录，必须包含 `client_id`。GUI 即时临时气泡不是第二条转录记录；重放只显示 core 确认后的块。

### 8.2 两种回放模式

| 模式 | 行为 | 用来测 |
|---|---|---|
| `instant` | 一次性灌入全部行 | 稳态渲染 / 布局与滚动的极限 |
| `timed` | **按 `ts` 的真实间隔**逐条投递 | 流式刷新、重绘合并、帧时 |

`timed` 模式下，`ts` 的差值是**节奏的唯一真相源**——不要自己编延迟。

### 8.3 遇到 `ask` 时

`ask` 的正确回答**不可能存在于夹具里**（它是 GUI→core 的消息）。因此：

- `timed` 回放遇到 `ask` 时，把它**照常显示**并暂停在 `waiting`；
- 用户点选后，回放**继续**下一条 core 消息；
- 无人值守的自动跑批时用 `--auto-answer allow` 之类开关跳过等待。

★★ **回答的隐含边界（这条是 I3 能落成机检的前提）**：夹具里 core 的 `state` 由 `waiting` **回到 `running`**，
就代表它**已经收到了回答**。于是 I3 在夹具上不必检查不可见的 `answer`，只检查
「`ask` → 紧跟 `state=waiting` → 在 `state=running` 之前不得再发 `ask`」。

### 8.4 随附夹具

| 文件 | 用途 |
|---|---|
| `fixtures/demo-session.jsonl` | **正常路径**：完整一场会话（流式 / 工具成功 / 工具失败 / 权限门 / usage / 收尾），43 条消息，`seq` 连续无缺口 |
| `fixtures/hostile/seq-gap.jsonl` | **I4 的负向用例**：`seq` 缺口（3→5）+ 一个未知 `t`（`telemetry`）+ 一个指向不存在块的 `block_end` + 一条落在 `block_end` 之后的 `delta` |
| `fixtures/hostile/truncated-final-line.jsonl` | **§1.2 的负向用例**：最后一行被截断（半个 JSON） |
| `fixtures/hostile/missing-client-id.jsonl` | ★ **v3 / I9 的负向用例**：`kind:"user"` 块没有 `client_id`，GUI 的临时气泡无处确认（要么永久停在「发送中」，要么被重复插入） |
| `fixtures/hostile/duplicate-client-id.jsonl` | ★ **v3 / I9 的负向用例**：两个用户块共用 `client_id`，确认会落到其中任意一个 —— 这类错位在 UI 上表现为「气泡跳位」，而每一块单独看都合法 |
| `fixtures/hostile/workspace-bad-ack.jsonl` | ★ **v3 / I10 的负向用例**：`ok:false` 缺 `message` + `request_id` 重复 + `ok` 是字符串 `"yes"`。最后一条最阴：真值字符串在弱类型解析下会被当成成功，于是失败切换被当成成功、GUI 更新到一个 **core 并未采用**的目录 |
| `fixtures/realistic/realistic-session.jsonl` | **真实形态基线**：Markdown / 长日志 / 失败工具 / 11 个权限门 / 220 块 / 1213 条消息，`seq` 无缺口。用于「像真会话一样长什么样」的读数 |
| `fixtures/realistic/gen_realistic.py` | **确定性生成器**：`--blocks N --seed S --pace F`，同参 ⇒ 逐字节相同 |
| `fixtures/scale/scale-transcript-2000.jsonl` | **规模基线**：2000 块 / 250 工具对 / 8906 条消息 / **921 KB**（`wc -c` = 920960；v3 给每个 user 块补 `client_id` 前是 916134，即表中旧值 916 KB —— 逐字节长大的夹具必须同步数字，否则「916 KB」会永远停在 v2），全部不变量成立。用于评估指标 ②（长转录滚动延迟与内存）；**建议 `instant` 回放**（`timed` 约 1.6 分钟） |
| `fixtures/scale/gen_scale.py` | **确定性生成器**：`--blocks N --seed S`，同参数必得**逐字节相同**输出 ⇒ 2000 / 5000 / 20000 是**旋钮**，不是砖 |
| `fixtures/cot/cot-session.jsonl` | **思维链基线**（开源推理模型）：12 轮，每轮一段**长、流式、本应折叠**的思维链 + 短回答。44 块 / 934 deltas / 1044 消息。★ 用 `kind:"reasoning"`（v2 一等公民）；`hello` 带 `context:128000`（百分比分母）；每个思维链 `block_end` 带 `tokens`（标题副标） |
| `fixtures/cot/gen_cot.py` | **确定性生成器**：`--turns N --thinking-chars C --kind reasoning\|unknown\|assistant --context N --tokens N`。用途：① `--thinking-chars` 做**长度剂量**（`measureChars/measureCalls` 随长度单调上升）② `--kind` 做**渲染形态对照**（收起 vs 可见）③ `--context 0` 做**分母缺失**降级路径（GUI 必须显示 `—`）④ `--tokens 0` 做**副标缺失**路径（不得用字符数冒充） |
| `fixtures/subagent/parallel-two-agents.jsonl` | ★ **v5 正向基线**（`protocol:5`）：主代理在同一条助手消息里连发两个 `task`（两次 `ask` 串行过门），两个子代理**并行**跑——`delta` 在 `a1`/`a2` 之间交错，各自 `agent phase=end` 后由两条 `tool_result` 回到各自的 `task` 卡。用途：子代理缩进、归属竖线、代理卡的读数基线 |
| `fixtures/hostile/agent-undeclared.jsonl` | ★ **v5 / I12 负向**：块携带一个**从未 `start`** 的 `agent`——子行会挂在一个不存在的代理上 |
| `fixtures/hostile/agent-after-end.jsonl` | ★ **v5 / I12 负向**：`phase=end` **之后**仍有该代理的块——代理已经收尾，界面却还在长行 |
| `fixtures/hostile/parent-dangling.jsonl` | ★ **v5 / I13 负向**：`parent` 指向一个**不存在**的块——归属竖线无处可连 |
| `fixtures/jobs/background-task.jsonl` | ★ **v6 后台作业正向基线**（`protocol:6`）：`run_command background=true` 过 ask 门 → `job phase=start`（`call` 指向 tool_call 块）→ 输出增量 → `job_output` 取到增量 → `job_kill` → `job phase=end status=killed`。用途：作业卡（标题挂 j1+终态、正文尾部输出）与 `--job-probe` 的读数基线；同批负对照 = demo 夹具（无 `job` 消息 ⇒ 零后台字样） |
| `fixtures/hostile/job-output-before-start.jsonl` | ★ **v6 / I14 负向**：`phase=output` 出现在任何 `start` 之前——GUI 会给一个不存在的作业建卡，模型侧也无从对账 |
| `fixtures/proposal/write-edit-run-asks.jsonl` | ★ **v5/v6 提案卡正向基线**（`protocol:6`）：四个 `ask` 各带 `detail`——`write_file`（新文件 = 全 `+` 行 diff）/ `edit_file`（替换片段 diff）/ `run_command`（完整命令 + cwd + 超时）/ **`mcp`**（服务 + 真实工具名 + argsKv，2026-11-06 增补）。每个 `ask` 严格配对 `state=waiting → state=running`。用途：提案卡展开体与 `--proposal-probe` 的读数基线；同批负对照 = 既有 demo 夹具（无 `detail` ⇒ 零 diff 行） |
| `fixtures/todo/todo-session.jsonl` | ★ **v7 待办清单正向基线**（`protocol:7`，**协议零改动**）：`todo_write` 三次整表覆盖——前两次合法（三项态各一次）、第三次 `status:"yolo"` 非法且其 `block_end ok:false`。用途：`--todo-probe` 的读数基线（合并只留最后一条 / 标题进度 / 非法不顶掉有效清单 / 重建稳定）；★ 它同时是「工具名不是协议面」的实证：GUI 按 `name` 自主解读，协议未增一字 |
| `fixtures/clarify/clarify-session.jsonl` | ★ **v7 结构化澄清卡正向基线**（`protocol:7`）：`ask_user` 两次调用（单选 + 多选，均带 `kind:"clarify"`、`options[].description`、`allowCustom:true`），各自配对 `state=waiting → state=running`（I3）与 `tool_result`。用途：`--clarify-probe` 的读数基线 |
| `fixtures/vision/user-images-session.jsonl` | ★ **v7 多模态用户附图正向基线**（`protocol:7`）：`kind:"user"` 携带 `images:[".ecdi/imports/demo-shot.png"]` 并回显。用途：用户气泡缩略图与 `--image-probe` 的读数基线 |
| `fixtures/permission/mode-switch.jsonl` | ★ **v7 权限模式正向基线**（`protocol:7`）：`hello.caps` 含 `"permission"`、`hello.permission:"ask"`；一次写工具调用（无 `ask`，示意 edit 档）+ 一条 `mode ok:true mode:"edit"` 确认 + 一条 `mode ok:false`（未知值，带 message）。用途：`--perm-probe` 的读数基线（cap 门控 / 确认→文案 / 失败不改档）；负对照 = demo 夹具（无 cap ⇒ 控件必须不出现） |
| `fixtures/hostile/mode-bad-ack.jsonl` | ★ **v7 / I15 负向**：`mode` 确认 `ok:true` 但 `mode:"yolo"` + `ok` 为字符串 `"yes"` + `ok:false` 缺 `message` + id 重复 + `ok:true` 出现在 `running` —— 合起来覆盖 I15 的五条义务 |
| `fixtures/mcp/status.jsonl` | ★ **2026-11-06 MCP 状态可见性正向基线**（`protocol:6`）：`hello.mcp` 带 3 个正常服务（fs 3 工具 / remote 4 工具（`transport:"http"`）/ smoke 2 工具）、1 个失败服务 `broken`、1 个禁用；`hello` 之后跟一条 `[MCP] 服务 broken 启动失败` 的 `system` 块。用途：会话头副标、检视栏 MCP 卡、远程传输标识、失败行与 `--mcp-probe` 的读数基线；负对照 = demo 夹具（无 `mcp` 字段 ⇒ 整段缺席） |
| `fixtures/checkpoint/checkpoint-session.jsonl` | ★ **v7 检查点正向基线**（`protocol:7`，`caps` 含 `checkpoints`）：两轮写文件各一条 `checkpoint created`（含 diff）+ 一条 `rollback ok:true`。用途：Diff 审阅抽屉与 `--checkpoint-probe` 的读数基线 |
| `fixtures/hostile/checkpoint-bad-ack.jsonl` | ★ **v7 / I16 负向**：`rollback ok:true` 出现在 `running` 态 + `id` 重复 + `ok` 为字符串 + `ok:false` 缺 `message` |
| `fixtures/hostile/user-images-too-many.jsonl` | ★ **v7 / I9 负向**：`kind:"user"` 的 `images` 有 5 项，超过「最多 4 张」 |
| `fixtures/orchestrator/plan-execute-session.jsonl` | ★ **v7 双模型编排正向基线**（`protocol:7`，`caps` 含 `orchestrator`）：`handoff_to_executor` → `orchestrator(execute)` → `request_replan` → `orchestrator(plan)` → `handoff_to_executor` → `orchestrator(execute)`。用途：`--orchestrator-probe` 的读数基线 |
| `fixtures/hostile/orchestrator-bad-phase.jsonl` | ★ **v7 / I17 负向**：`orchestrator` 携带非法 `phase:"review"`、空 `model:""` 与负 `handoffCount:-1`；★ 2026-12 增补：`thinkingEffort` 为非字符串（I17 按「出现即必须为字符串」判负） |
| `fixtures/timers/oneshot-timer.jsonl` | ★ **v7 一次性会话定时器正向基线**（`protocol:7`，`caps` 含 `timers`）：`timer create`（`delaySeconds:5`、`label` / `prompt`、`call` 指向一次 `tool_call`）→ 到期 `timer fire`。用途：`--timer-probe` 的读数基线（模型定时器全部到达终态、无未知类型）；负对照 = demo 夹具（无 `timer` ⇒ 不建定时器状态） |
| `fixtures/hostile/timer-fire-before-create.jsonl` | ★ **v7 / I18 负向**：`phase:"fire"` 出现在任何 `create` 之前——GUI 会给一个不存在的定时器建状态，取消也找不到对象 |

**否定型断言必须配正对照**：先用 `demo-session.jsonl` 证明路径通，再用 hostile 目录证明失败被**显式**暴露。

★ **三十八份夹具的版本声明**（2026-11-06 起；2026-12-16 按 `hello.protocol` 重新复核）：`protocol:3` **11 份**（demo / realistic / scale / cot / markdown + hostile `seq-gap` / `truncated-final-line` / `no-trailing-lf` / `missing-client-id` / `duplicate-client-id` / `workspace-bad-ack`），`protocol:5` **5 份**（`subagent` 正向 ×2 + hostile `agent-undeclared` / `agent-after-end` / `parent-dangling`），`protocol:6` **6 份**（`model-thinking` / `jobs` 正向 / `proposal` / `mcp/status` + hostile `job-output-before-start` / `model-thinking-nonstring`），`protocol:7` **16 份**（`checkpoint` / `clarify` / `orchestrator` / `permission` 正向 ×2 / `plan` / `timers` / `todo` / `vision` / `webfetch` + hostile `checkpoint-bad-ack` / `mode-bad-ack` / `mode-bad-plan-askid` / `orchestrator-bad-phase` / `timer-fire-before-create` / `user-images-too-many`）。这不是凑数：I9 / I10 只约束
`hello.protocol >= 3`、I12 / I13 只约束 `>= 5`，若 hostile 停在低版本，负向用例会被版本门整个豁免 ——
它会**永远通过**，而永远通过的负向用例与不存在无法区分（§8.5 末尾那条的同族错误）。
`validate.py` 按 `hello.protocol` 分流，不按文件名或目录名。

### 8.5 可执行规格

`protocol/validate.py` 是 §5 不变量与 §1 编码约定的**可执行形式**——协议文档说「必须怎样」，它负责「真的拦得住」：

```
python protocol/validate.py            # 退出码 = 未通过预期的夹具数
```

| 目录 | 期望 |
|---|---|
| `fixtures/hostile/**` | **必须触发至少一条**不变量 |
| 其余全部 | **必须满足全部**不变量 |

★★ **hostile 夹具「什么都没触发」= 失败**，不是通过。理由与 ECDI 里那条一致：
**一个恒成立的负向用例，与没有这个用例无法区分**。

---

## 9. 版本与兼容

**当前版本 = `7`**。`hello.protocol` 是 core 声明的版本；本仓库 GUI 支持**上限 = 7**（`kProtocolMaxSupported`，`gui/src/AppInternal.h`——改这里必须与本节表格同步）。

- `protocol` 是**主版本**。core 的 `protocol` > GUI 支持的上限 ⇒ **GUI 拒绝连接并显示原因**，不做降级猜测。
  ★ **`hello` 不携带 `protocol` 字段时按 v1 处理**（v1 时代该字段是必填，但宽容比拒连更安全——
  缺字段不是「更高的版本」，无法据此判定不兼容）。
- 同一主版本内：**只增不改不移除**字段；新增字段必须可被旧 GUI 忽略（I5）。
- 改任何已列出的字段语义 ⇒ 主版本 +1。

| 版本 | 日期 | 变更 | 旧 GUI 的表现 |
|---|---|---|---|
| **7** | 2026-12-05（12-06 扩档；12-12 增补检查点；12-14 增补记忆；12-15 增补 MCP 热重载 / 定时器） | §3.1 `caps` 增 `"permission"` + 可选 `hello.permission`（`plan`/`ask`/`edit`/`auto`）· §3.15 新增 core→gui `mode` 确认 · §4 新增 gui→core `mode` 请求（cap 门控，idle-only）· §5 新增 **I15** · §3.15 增四档语义表（含 `plan` 只读裁表硬拒、`auto` 强制 L1 沙盒+工作区监禁+破坏性命令回 ask）与「自动」徽标判据（由「该卡前有没有 `ask`」推导，不新增消息）· **2026-12-12 增补（仍属 v7，只增不改）**：§3.1 `caps` 增 `"checkpoints"` · §3.16 / §4 新增 `checkpoint` 控制面消息（`phase:"created"` / `phase:"rollback"`）· §5 新增 **I16** · **2026-12-13 增补**：§3.1 `caps` 增 `"orchestrator"` + 可选 `hello.orchestrator` · §3.17 新增 `orchestrator` 阶段消息 · §5 新增 **I17** · **2026-12-14 增补**：§3.1 增可选 `hello.memories` · §3.18 新增 core→gui `memories` 状态面消息 · **2026-12-15 增补**：§4 增 `mcp_reload` 请求 · §3.1 `caps` 增 `"timers"` · §3.19 新增 `timer` 控制面消息 · §4 增 `timer_cancel` · §5 新增 **I18** | v6 GUI 拒连（上限规则）。★ 这正是要的：`edit`/`auto` 档让写文件或常规命令不再弹窗，而 v6 GUI 不认识 `hello.permission` ⇒ 会**静默自动执行**；升主版本把它变成显式拒连，而不是静默降级 |
| **6** | 2026-11-05 | §3.13 新增 `job`（后台作业生命周期：`start`/`output`/`end`；**不进 `state`、不进 `usage`**）· §3.1 `caps` 增 `"jobs"` · §3.6 `detail` 增可选 `background` · §5 新增 **I14** · §7 增后台作业卡渲染规格（挂在发起它的 run_command 卡）· §1.3 子进程输出统一转 UTF-8（GBK 控制台）· **2026-11-06 增补（仍属 v6，只增不改）**：§3.6 `detail.tool` 枚举增 `"mcp"` 判别值（`server`/`toolName`/`argsKv` 三字段），§7 增 mcp 提案卡键值行规格——MCP 工具的 ask 自此带 detail（此前刻意不带，一版复合名事故后回落问句） · **2026-11-06 增补（三）**：§3.1 增可选 `hello.mcp`（MCP 启动期状态：`source`/`config`/`services`/`failed`/`disabled`/`problem`；`caps.mcp` 语义不变），§7 增会话头副标/检视栏 MCP 卡/失败 `system` 行——产品面可见性（此前配了 `mcp.json` 界面无任何确认）；**同日增补（四）**：`hello.mcp.services[].transport`（`stdio`/`http`/`sse`，远程传输标识；MCP 传输本身不新增协议消息） | v5 GUI 把 `job` 按 I5 **忽略并计数**（`unknownTypes` +1）⇒ 后台作业不可见，但**不崩、不丢转录**；对 `tool:"mcp"` 落一行「（提案类型 mcp）」中性说明（回落义务），不崩不空卡。★ 声明 `protocol:6` 的 core 会被 v5 GUI **拒绝连接**（§9 上限规则）⇒ core 升 6 必须同步升级 GUI |
| **5** | 2026-11-04 | §3.12 新增 `agent`（子代理生命周期：`start`/`end`、独立轮数与 token 用量；**不进 `state`、不进 `usage`**）· §3.3 增可选 `agent` / `parent`（归属正交维度，**不新增 `kind`**）· §3.1 `caps` 增 `"agents"` · §5 新增 **I12 / I13** · §7 增子代理缩进与归属竖线的渲染规格 · **2026-11-05 增补（仍属 v5，只增不改）**：§3.6 `ask` 增可选 `detail`（提案卡：write/edit 带 `diff`、run/task 带结构化字段；渲染数据**非不变量对象**，validate 不查），§7 增 `ask` 提案卡渲染规格 | v4 GUI 把 `agent` 按 I5 **忽略并计数**（`unknownTypes` +1），`agent`/`parent` 是未知字段也按 I5 忽略 ⇒ 子代理的行**全部平铺在根层级**、代理卡不存在，但**不崩、不丢内容**；`detail` 同为未知字段被忽略 ⇒ 问句照显、无提案体。★ 声明 `protocol:5` 的 core 会被 v4 GUI **拒绝连接**（§9 上限规则）⇒ core 升 5 时必须连同 `caps` 声明 `agents` |
| **4** | 2026-10-25 | §4 新增 gui→core `model`（提供商/模型热切换，cap `"model"`；仅 `idle` 合法，排队语义在 GUI）· §3.11 新增 core→gui `model` 确认（I10 同族）· §5 新增 **I11** · §3.7 `usage` 增可选 `context`（分母按轮覆盖，§3.1 的未定项定案）· **2026-10-27 增补**：§4 `model` 请求增可选 `model`（同一端点下换模型；省略 = 沿用注册表），§3.11 明确「取不到模型名必须回 `ok:false`」 | v3 GUI 把 `model` 消息按 I5 忽略并计数（`unknownTypes` +1），不能热切换但一切照旧；声明 `protocol:4` 的 core 会被 v3 GUI **拒绝连接**（§9 上限规则），故 core 升 4 时必须连同 caps 声明 `model` |
| **3** | 2026-10-20 | §4 新增 `workspace`（含路径规范化、不改 `state`、未决遇断开算失败）；`prompt.client_id` + GUI 即时临时用户气泡 / core 同 id 确认；§3.8 `error.client_id`（拒绝可定位）；§3.1 `caps` 必须声明 `workspace`；§5 新增 **I9** / **I10**；§7 新增待确认 / 失败气泡两个渲染态；§8 明确临时块不进入规范转录与回放 | v2 GUI 不认识 `workspace` 与新 `prompt` 语义，不能实现工作区切换和即时气泡；高版本必须拒绝 |
| **2** | 2026-10-14 | §3.3 加 `reasoning` · §5 加 **I8** · §7 加 `reasoning` 渲染形态 · §3.1 加 `hello.context` · §3.5 加 `block_end.tokens` | **v1 GUI 不崩、不丢内容**——`reasoning` 落进「未知 `kind`」的中性渲染路径（可见气泡 + 显式提示），只是**不折叠**；`context`/`tokens` 是未知字段，按 I5 忽略（百分比显示 `—`）。这正是 I5/I8 的用途 |
| 1 | 2026-10-03 | 初版 | — |

---

## 10. 这份协议服务于哪些评估

| 评估指标（对 ECDI） | 协议里对应的量具 |
|---|---|
| ① 流式 N token/s 下的重绘次数与帧时 | `delta` 的条数与 `ts` 间隔；GUI 侧统计每次 `delta` 引发的重绘 |
| ② 长转录的滚动延迟与内存 | `block_*` 的条数（夹具可放大到数千） |
| ③ `PostToUi` 突发下的顺序与丢失 | **`seq` 连续性（I4）** |
| ④ 跨 DPI 文本测量一致性 | 同一夹具在两个 DPI 下渲染，比对换行与滚动宽度 |
| ⑤ 做一个真实 GUI 花了多少行 / 多久 | 本协议的实现规模本身就是这个数字 |
