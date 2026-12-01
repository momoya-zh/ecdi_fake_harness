# ECDI_fake_harness v0.1.0 — Prebuilt Windows x64

A tool-using LLM agent runtime in Go (`ecdi-core.exe`) paired with a native C++20 Windows desktop client (`harness_gui.exe`) over a versioned JSONL protocol (`v6`, invariants `I1–I14`). No MSVC or ECDI build setup required to try it.

一个用 Go 编写的 agent runtime（工具循环 / ask 权限门 / L1 沙盒 / 子代理 / 后台作业 / MCP host）+ 基于 ECDI 的原生 Windows 桌面客户端。解压即用，无需自己配置 MSVC 或编译 ECDI。

## What's in the zip

- `harness_gui.exe` — Native Windows x64 desktop client
- `ecdi-core.exe` — Real Go agent runtime (supports `--provider=script` without an API key, or any OpenAI-compatible endpoint)
- `fake-core.exe` — Scripted deterministic fake core for replay & regression
- `fixtures/` — Sample JSONL session streams (normal turn, parallel subagents, background jobs, ask proposals, MCP status, markdown blocks)
- `RUN.txt` — Quick-start commands
- `LICENSE` & `THIRD-PARTY-NOTICES.md` — MIT license and FreeType (FTL) / ECDI (MIT) binary distribution notices
- `SHA256SUMS.txt` — Per-file SHA-256 checksums

## Quick Start (No API Key Needed)

1. **Instant transcript replay**:
   ```bat
   harness_gui.exe --replay fixtures\demo-session.jsonl --instant
   ```
2. **Zero-credential real agent loop** (real tools, `ask` permission gate, and background jobs via `--provider=script`):
   ```bat
   harness_gui.exe --core ecdi-core.exe --core-args "--provider=script --workspace=."
   harness_gui.exe --core ecdi-core.exe --core-args "--provider=script --script=job --workspace=."
   ```
3. **Connect a real OpenAI-compatible model**:
   - Double-click `harness_gui.exe` to configure Base URL, Model, and API Key (stored in Windows Credential Manager, never written to config files), or run:
   ```bat
   set ECDI_CORE_KEY=sk-...
   harness_gui.exe --core ecdi-core.exe --core-args "--base-url=https://your-endpoint/v1 --model=your-model"
   ```

## Screenshots

<!-- 发布前建议直接把 2~3 张真机截图拖进 GitHub Release 编辑框 -->

## Requirements & Honest Limits

- **VC++ Redistributable required**: `harness_gui.exe` is `/MD`-linked and requires **Microsoft Visual C++ 2015–2022 Redistributable (x64)**. Missing it will cause silent crash on startup.
- **Unsigned binaries**: Windows SmartScreen will show a warning on first run (*More info → Run anyway*).
- **Live model inference requires an API key**: Without a key you can run fixture replay, `fake-core.exe`, and `ecdi-core.exe --provider=script` (`demo` / `job`).
- **Protocol spec**: `PROTOCOL.md` lives in the source repository (`protocol/PROTOCOL.md`) and is intentionally omitted from the zip to avoid stale copies.

## Checksum

```text
<发布前填入 python tools/make-dist.py --version 0.1.0 输出的 zip SHA256>  ecdi-harness-0.1.0-win64.zip
```
