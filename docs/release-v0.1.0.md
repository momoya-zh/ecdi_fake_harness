# 发布包 v0.1.0（预编译 Windows x64）

> **这一份是给「不想先装 MSVC 和 ECDI」的人看的。**
> 仓库里最有说服力的部分——工具循环、ask 权限门、子代理、后台作业、MCP host——
> 都藏在一个需要自建 ECDI 安装前缀才能编译的 GUI 后面。发布包把**已经编好**的
> 三个 exe 与最少的夹具打成一个目录，解压即跑。
>
> 状态：**就绪（2026-12-01）**。本文件是维护者打包与验收清单；面向下载者的 GitHub Release 正文见 [`docs/release-notes-v0.1.0.md`](release-notes-v0.1.0.md)。打包由 `tools/make-dist.py` 完成；**上传是用户自己的动作**，本文只给命令，不代跑。

## 包里有什么，为什么是这些

| 文件 | 为什么在这个包里 |
|---|---|
| `harness_gui.exe` | 桌面客户端本体。**/MD 链接 ⇒ 需要 VC++ 2015-2022 Redistributable（x64）**，干净机器缺了会闪退且无提示 |
| `ecdi-core.exe` | 真 agent core（Go，静态，无运行库依赖）。支持 `--provider=script` 零凭据试跑，或接 `--base-url/--model/--key` 跑真模型 |
| `fake-core.exe` | 脚本化假 core（Go，静态）。**不调模型**，专给回放与回归用——确定性对照流程靠它 |
| `fixtures/demo-session.jsonl` | 正常路径的一场完整会话（43 条消息） |
| `fixtures/parallel-two-agents.jsonl` | 子代理并行：两条 `task`、交错 delta、各自收尾 |
| `fixtures/background-task.jsonl` | 后台作业：`job start/output/end` + `job_output`/`job_kill` |
| `fixtures/write-edit-run-asks.jsonl` | ask 提案卡：write/edit 的 unified diff、run 的完整作用域 |
| `fixtures/status.jsonl`（mcp） | MCP 启动状态：2 个正常服务 + 1 个失败 + 1 个禁用 |
| `fixtures/blocks-session.jsonl` | 富内容：heading / fence / list / quote / hr 齐全 |
| `RUN.txt` | 上手命令 + 注意事项（给下载者，不是给开发者） |
| `LICENSE` | 本项目 MIT 许可证 |
| `THIRD-PARTY-NOTICES.md` | FreeType（FTL）与 ECDI（MIT）二进制分发声明，须与 `harness_gui.exe` 同目录保留 |
| `SHA256SUMS.txt` | 逐文件校验和 |

★ **刻意不进包**：`scale-transcript-2000.jsonl`（921 KB，规模基线，只有跑性能读数的人要）、
`realistic-session.jsonl`（真实形态基线，同上）、`PROTOCOL.md`（契约随源码走，发布包不复制一份
会过期的副本）、任何 `evals/` 读数（那是评估资产，不是运行物料）。

## 打这个包（仓库根目录，CMD）

```bat
python tools\make-dist.py --check-only
python tools\make-dist.py --version 0.1.0
```

第一条只体检：三个 exe、夹具、`LICENSE`、`THIRD-PARTY-NOTICES.md` 在不在，以及 GUI 动态依赖了哪些运行库。缺什么它会**直接说**该跑哪条构建命令，不会打半成品。

第二条落 `dist\ecdi-harness-0.1.0-win64\` 与同名 `.zip`，并打印**包的** sha256。
zip 内时间戳固定 ⇒ 同样的输入打出同样的包，便于复核。

前置（第一次跑才需要）：

```bat
cmake -S gui -B gui\build -G Ninja -DCMAKE_BUILD_TYPE=Release -DECDI_PREFIX=third_party\ecdi
cmake --build gui\build
cd core && go build -o bin\ecdi-core.exe .\cmd\ecdi-core && go build -o bin\fake-core.exe . && cd ..
```

## 上传前必须自己验一遍

```bat
cd dist
powershell -c "Expand-Archive ecdi-harness-0.1.0-win64.zip -DestinationPath . -Force"
cd ecdi-harness-0.1.0-win64

rem 1) 静态回放验收
harness_gui.exe --replay fixtures\demo-session.jsonl --instant --auto-close 8000
echo 退出码 %ERRORLEVEL%

rem 2) 零凭据真 agent 循环验收（deny 后不落盘）
harness_gui.exe --core ecdi-core.exe --core-args "--provider=script --workspace=." --auto-prompt "run demo" --auto-answer deny --auto-close 8000
echo 退出码 %ERRORLEVEL%
```

期望：窗口出现、两条各自跑完后自动退出、退出码均为 `0`，且第 2 条因 `deny` 不应产生 `.ecdi\script-demo.txt`。
★ **`--auto-close` 不能省**：不带它 app 不会自己退，跑批会挂在那里等人点叉。
★ 这一步是**人工验收**，不是自动化判据——`regress.py` 跑的是源码树的构建产物，不是这个 zip。

## 上传（**对外动作，需要你显式执行**）

### 方式 A：打 Tag + GitHub 网页上传（推荐首次使用）

```bat
git tag -a v0.1.0 -m "v0.1.0 - agent core + desktop client, prebuilt"
git push origin v0.1.0
```

然后在 GitHub 仓库 `releases/new` 页面选择 `v0.1.0`，将 [`docs/release-notes-v0.1.0.md`](release-notes-v0.1.0.md) 内容填入正文（可顺手拖入 2~3 张截图并填入包 SHA256），上传 `dist\ecdi-harness-0.1.0-win64.zip`。

### 方式 B：使用 `gh` CLI

```bat
gh release create v0.1.0 dist\ecdi-harness-0.1.0-win64.zip ^
  --title "v0.1.0 - agent core + desktop client, prebuilt" ^
  --notes-file docs\release-notes-v0.1.0.md
```

★ 本仓库的纪律：**commit ≠ push**，**打包 ≠ 发布**。这里的命令我不代跑，也不替你按回车。

## 诚实的边界（发布说明里要原样保留）

1. **需要 VC++ 2015-2022 Redistributable（x64）**。缺了闪退且无提示——这是 `/MD` 链接的
   必然结果（ECDI 安装前缀只提供 `/MD`，混用 `/MT` 会跨 CRT 分配堆内存，比要求装运行库更糟）。
2. **不带 key 可跑回放、假 core 与 `--provider=script`**，看不到真模型推理。`ecdi-core.exe --provider=script`
   已可零凭据走完真工具循环、ask 权限门与后台作业（`demo` / `job`），而真模型推理仍需 OpenAI 兼容端点与 API key。
3. **没有 GIF / 截图**，源码仓内刻意留空（建议发布时直接在 GitHub Release 编辑器里拖入 2~3 张真机截图）。
4. **没有代码签名**。Windows SmartScreen 会拦一次「更多信息 → 仍要运行」。
5. 包里**没有** `PROTOCOL.md`；协议与不变量以源码仓为准，避免二手副本过期。
