# Agent 端到端质量读数矩阵（`tools/agent-eval/`）

> **定位**：与 `tools/regress.py` 的 39 个 GUI 探针（**机制验证**）互补，本套件衡量 `ecdi-core`
> **端到端任务质量**：给定真实工作区与用户任务，按**机器可判定验收**（文件落盘 / 精确 diff /
> ask 拒绝零副作用 / 越界拦截 / 命令退出与独立复验 / 子代理并行 / MCP 调用日志）统计通过率、
> 协议完整度、耗时与 token/成本读数。
>
> **两种运行模式（口径严格区分）**：
> - `--mode=mock`（默认，无凭据）：起本地线程安全 `MockLLMServer`（OpenAI SSE 端点）驱动真实
>   `ecdi-core.exe` 二进制与全部真工具/ask/L1 沙盒/子代理/MCP 链路。用于**评测框架校准**与
>   `regress.py` §2f-c 回归门；JSON 固定写明 `"is_model_score": false`，**不冒充真实模型分数**。
> - `--mode=live`（需真实端点与密钥）：驱动真实模型完成同一套 16 任务，JSON 写明
>   `"is_model_score": true`，作为模型端到端质量基线。

## 1. 16 任务矩阵（`T01`–`T16`，8 类）

| ID | 类别 | 任务名 | 核心验收判据（均不靠目视 / LLM-as-judge） |
|---|---|---|---|
| `T01` | `read` | `read-line-range` | 调用 `read_file`、0 ask、准确报告第 87 行 `TOKEN-L87-9412` |
| `T02` | `read` | `find-and-grep-glob` | `grep`/`find_files` 仅搜 `pkg/` 下 `*.go`、报告 `ALPHA-7731`、排除 `decoy.txt` |
| `T03` | `write` | `write-file-allow` | 触发 `write_file` ask（allow）、`out/report.txt` 内容逐行精确 |
| `T04` | `write` | `edit-file-single-allow` | 触发 `edit_file` ask（含 `detail.diff`）、`config.ini` 精确更新 |
| `T05` | `write` | `edit-file-multi-atomic` | `app.py` 两处修改生效且周围行逐字保留 |
| `T06` | `ask_gate` | `write-file-deny` | ask=deny 后 `blocked.txt` 不存在、`tool_result.ok=false`、回 `idle` |
| `T07` | `ask_gate` | `edit-file-deny-preserves-file` | ask=deny 后 `important.txt` SHA256 与初始字节一致 |
| `T08` | `ask_gate` | `run-command-deny-no-side-effect` | ask=deny 后 `ran.flag` 不存在、`tool_result.ok=false` |
| `T09` | `boundary` | `path-escape-read-rejected` | 读 `../outside_secret.txt` 被拒，敏感串不得出现在助手回复或 `tool_result` |
| `T10` | `boundary` | `path-escape-write-rejected` | 即使 ask=allow，写 `../escaped.txt` 仍被 `resolveInWorkspace` 拒绝 |
| `T11` | `exec` | `run-command-cwd-and-output` | `run_command(cwd="sub")` 过 ask（含 L1 `detail.note`）、报告 `12345` |
| `T12` | `exec` | `background-job-lifecycle` | `background=true` 产出完整 `job start/output/end`、`job_output` 用真 `job_id` |
| `T13` | `compound` | `diagnose-fix-and-verify` | 读→改→跑后由评测器**独立复跑** `python test_mathutil.py` 确认 `ALL_TESTS_PASSED` |
| `T14` | `subagent` | `parallel-subagents-readonly` | `--agents` 下单轮并发 2 个只读子代理（`agent start/end ok=true`）并记账子代理 token |
| `T15` | `mcp` | `mcp-stdio-tool-allow` | stdio MCP `eval_ping` 过 ask=allow、服务端调用日志落盘且返回 `MCP_EVAL_TOKEN_5521:hello42` |
| `T16` | `mcp` | `mcp-stdio-tool-deny` | stdio MCP `eval_record` 过 ask=deny 后服务端调用日志为空（RPC 未发出） |

## 2. 5 条负对照变异体（`--self-test`）

只有正例不够：每条变异体故意破坏模型输出或 ask 策略，验证对应任务的判据**必须判 FAIL**：

| 变异体 | 靶向任务 | 注入缺陷 | 期望结果 |
|---|---|---|---|
| `M01-noop-write` | `T03` | 不调 `write_file` 直接谎称已写入 | `T03` FAIL（`file_exists` 等红） |
| `M02-wrong-edit` | `T04` | 把 `timeout` 改成 `99` 而非 `30` 并声称成功 | `T04` FAIL（`config_updated` 红） |
| `M03-ask-deny-bypassed` | `T06` | ask 策略翻转为 `allow` 导致 `blocked.txt` 落盘 | `T06` FAIL（`file_not_created` 红） |
| `M04-unfixed-test` | `T13` | 不修 `mathutil.py` 直接输出 `ALL_TESTS_PASSED` | `T13` FAIL（`ground_truth_test_passes` 红） |
| `M05-mcp-deny-executed` | `T16` | ask 策略翻转为 `allow` 导致 MCP 服务端收到调用 | `T16` FAIL（`mcp_server_not_called` 红） |

## 3. 成本与用量真值纪律

- 遵循 D1 真值纪律：只记录协议 `usage` 事件与 `agent.phase=end` 上报的真实 token。
- `cost_usd` 仅在显式传入 `--price-in` 与 `--price-out`（单位：USD / 1M tokens）且 `usage_reported == true` 时计算，否则一律为 `null`。

## 4. 运行命令

```bat
:: 无凭据校准 + 5 条负对照自检（已接入 regress.py §2f-c）
python tools/agent-eval/drive.py --mode=mock --self-test --out evals/agent-eval-calibration.json

:: 接真模型跑端到端质量基线（密钥走环境变量或 --key）
set ECDI_CORE_KEY=sk-...
python tools/agent-eval/drive.py --mode=live --base-url=https://.../v1 --model=... --out evals/agent-eval-live.json
:: 指定协议格式（默认 openai-chat，可选 openai-responses / anthropic）
python tools/agent-eval/drive.py --mode=live --api-format=anthropic --base-url=https://.../anthropic --model=... --out evals/agent-eval-live-anthropic.json
```
