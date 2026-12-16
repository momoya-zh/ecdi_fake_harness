# 工作区记忆系统设计方案（Workspace-Only Memory）

> 定稿日期：2026-12-14

## 1. 定位与边界

- **纯工作区作用域（不跨工作区）**：彻底移除全局 `data/memory` 目录与 `--global-memory` 标志，消除跨项目串味污染。
- **两类来源严格区分**：
  - **仓库契约（只读，团队共享）**：`<workspace>/AGENTS.md`（`source: "repo"`, `kind: "repo"`, `readonly: true`），记忆工具禁止修改。
  - **工作区私有记忆（可读写，本地演进）**：`<workspace>/.ecdi/memory/`（由 `.ecdi/.gitignore` 默认忽略）。
- **不包含历史会话检索**：仅管理提炼后的结构化结论，不索引 `.ecdi/sessions/` 对话转录。

## 2. 两层存储与预算模型

1. **常驻层（Always-on，受 `contextLimit * 10%` 预算约束，超限整份跳过）**：
   - `<workspace>/AGENTS.md`（`## 项目契约 (AGENTS.md)`）
   - `<workspace>/.ecdi/memory/MEMORY.md`（`## 工作区记忆 (Workspace Memory)`，含用户手写正文 + 受控索引区 `<!-- ecdi:memory-index:start --> ... <!-- ecdi:memory-index:end -->`）
   - 兼容层：`.ecdi/memory/*.md` 直接层其他文件（按文件名排序）
2. **按需专题层（On-demand，`.ecdi/memory/topics/<slug>.md`）**：
   - 使用轻量 YAML frontmatter：`type`（`preference` / `decision` / `pitfall` / `project_fact`）、`summary`、`paths`、`refs`、`updated`。
   - **不整份注入 system prompt**，仅通过 `MEMORY.md` 索引或专题索引区暴露摘要，按需用工具读取。
   - **过时校验**：加载与检索时对 `refs` 执行 `os.Stat`，缺失或越界时标记 `stale: true` 并附带 `[待复核]` 提示。

## 3. 专用记忆工具与权限矩阵

新增 4 个根代理专用工具（子代理 `depth >= 1` 不暴露）：
- `memory_search` / `memory_read`：只读检索与读取，免 `ask`。
- `memory_save` / `memory_delete`：受控写入与删除（校验 `slug`，原子同步 `MEMORY.md` 受控索引区并保留用户手写段落）：
  - **`edit` / `auto` 模式**：自动写入（免 `ask`）+ 纳入回合级 `checkpoints` 可回滚 + 转录流发送 `[记忆已自动写入]` / `[记忆已自动删除]` 系统提示 + 实时推送 `t:"memories"`。
  - **`ask` / `plan` 模式**：走 `ask` 确认门（带 `detail.diff` 预览）。
  - **双模型编排 `Planner` 阶段**：特许允许调用 `memory_save` / `memory_delete`（按当前权限档位生效），同时继续严格拦截代码写入与命令执行。

## 4. 协议与 GUI 闭环

- 新增控制面消息 `t: "memories"`（`PROTOCOL.md` §3.18），在记忆写入/删除、工作区切换、检查点回滚时权威覆盖刷新 GUI，严守「core 是唯一权威、GUI 不扫盘」纪律。
- GUI 右栏「记忆」卡区分 `[契约]`、`[索引]`、`[专题]`，失效项标黄 `[待复核]`，点击任意条目可直接打开侧边预览面板查看原文。

## 5. 实施回写（2026-12-14）

| 项 | 落地位置 / 事实 |
|---|---|
| 记忆引擎 | `core/internal/memory/memory.go`（常驻层加载与 10% 预算）+ `topics.go`（frontmatter 解析、slug 校验、`MEMORY.md` 受控索引区原子同步、`refs` 过时校验） |
| 工具层 | `core/cmd/ecdi-core/memory_tools.go`：`memory_search` / `memory_read` 免 ask；`memory_save` / `memory_delete` 过 ask（`detail.diff`）；子代理不暴露 |
| 宿主集成 | `session.go`：启动时 `loadMemories()` 注入 system prompt 并下发可选 `hello.memories`；写入 / 删除 / 工作区切换 / 检查点回滚时下发 `t:"memories"` 权威覆盖 |
| 协议 | `PROTOCOL.md` §3.1 可选 `hello.memories` + §3.18 `t:"memories"`；`validate.py` 已收 `memories` 进已知 `t` 集 |
| GUI | `AppStream.cpp` 消费 `hello.memories` / `t:"memories"`；`AppHud.cpp RebuildMemoryList` 重建右栏「记忆」卡；HUD 会话副标追加「记忆 N」 |
| 预算边界 | `contextLimit > 0` 才启用 `contextLimit × 10%` 预算；`contextLimit <= 0`（容量未知）**不裁剪**，避免把「未知」当 0 处理 |
| 权限边界 | `edit` / `auto` 自动写并入回合检查点 + 系统提示；`ask` / `plan` 走 ask 门；Planner 阶段特许记忆写工具，同时仍拦截代码写入与命令 |
| 验证 | `memory_tools_test.go` 5 用例：仓库 / 专题分离、edit 自动写 + rollback、ask diff + deny、Planner 放行 + 跨工作区隔离、delete + stale 检索 |
| ★ 覆盖缺口（诚实登记） | GUI 侧**尚无专用 `--*-probe`**，也没有专门消费 `t:"memories"` 的协议夹具；当前回归门不直接断言记忆卡/Runtime 覆盖，只由 Go 测试与 `validate.py` 的已知类型检查兜底 |
