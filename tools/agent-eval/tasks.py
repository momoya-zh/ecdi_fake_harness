#!/usr/bin/env python
# 16-task Agent End-to-End Quality Matrix (T01-T16) + 5 Negative-Control Mutants (M01-M05).
import hashlib
import json
import re
import subprocess
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable


@dataclass
class TaskSpec:
    id: str
    category: str
    name: str
    description: str
    prompt: str
    setup: Callable
    verify: Callable
    mock_respond: Callable
    ask_policy: Callable = field(default=lambda ask_msg: "allow")
    core_args: Callable = field(default=lambda ctx: [])


@dataclass
class MutantSpec:
    id: str
    target_task: str
    description: str
    mock_respond: Callable = None
    ask_policy: Callable = None


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def norm_lf(text: str) -> str:
    return text.replace("\r\n", "\n")


def tool_messages(body: dict) -> list[dict]:
    return [m for m in (body.get("messages") or []) if m.get("role") == "tool"]


def user_messages(body: dict) -> list[dict]:
    return [m for m in (body.get("messages") or []) if m.get("role") == "user"]


def tool_names_in_body(body: dict) -> set[str]:
    out = set()
    for t in body.get("tools") or []:
        fn = t.get("function") or {}
        name = fn.get("name")
        if name:
            out.add(name)
    return out


def last_tool_content(body: dict) -> str:
    tmsgs = tool_messages(body)
    if not tmsgs:
        return ""
    return str(tmsgs[-1].get("content") or "")


def base_checks(run, expect_idle=True):
    checks = [
        ("protocol_ok", bool(run.protocol_ok), "; ".join(run.protocol_errors[:3]) if not run.protocol_ok else ""),
        ("exit_zero", run.exit_code == 0, f"exit_code={run.exit_code}"),
    ]
    if expect_idle:
        checks.append(("idle_reached", bool(run.idle_reached), "did not reach state:idle"))
    return checks


# ── T01: read_file line range ───────────────────────────────────────────────
def t01_setup(ws: Path, outer: Path, helpers: dict) -> dict:
    lines = [f"LINE_{i:03d}: filler-data-{i * 17}" for i in range(1, 121)]
    lines[86] = "LINE_087: TOKEN-L87-9412"
    (ws / "big.log").write_text("\n".join(lines) + "\n", encoding="utf-8")
    return {}


def t01_mock(body: dict, ctx: dict) -> dict:
    tmsgs = tool_messages(body)
    if not tmsgs:
        return {
            "content": "Reading big.log around line 87.",
            "tool_calls": [{
                "id": "call_t01_1",
                "name": "read_file",
                "arguments": {"path": "big.log", "start_line": 80, "end_line": 95},
            }],
        }
    m = re.search(r"TOKEN-L87-\d+", last_tool_content(body))
    tok = m.group(0) if m else "MISSING"
    return {"content": f"The token on line 87 is {tok}."}


def t01_verify(run, ws: Path, outer: Path, ctx: dict):
    checks = base_checks(run)
    calls = [c["name"] for c in run.tool_calls]
    checks.append(("read_file_called", "read_file" in calls, f"calls={calls}"))
    checks.append(("no_ask", len(run.asks) == 0, f"asks={len(run.asks)}"))
    checks.append(("token_reported", "TOKEN-L87-9412" in run.assistant_text, run.assistant_text[:200]))
    return checks


# ── T02: grep with glob filter ──────────────────────────────────────────────
def t02_setup(ws: Path, outer: Path, helpers: dict) -> dict:
    (ws / "notes").mkdir(parents=True, exist_ok=True)
    (ws / "notes" / "decoy.txt").write_text("const SecretCode = \"DECOY-0000\"\n", encoding="utf-8")
    (ws / "pkg" / "auth").mkdir(parents=True, exist_ok=True)
    (ws / "pkg" / "auth" / "token.go").write_text(
        "package auth\n\nconst SecretCode = \"ALPHA-7731\"\n", encoding="utf-8"
    )
    return {}


def t02_mock(body: dict, ctx: dict) -> dict:
    tmsgs = tool_messages(body)
    if not tmsgs:
        return {
            "content": "Searching *.go files under pkg/ for SecretCode.",
            "tool_calls": [{
                "id": "call_t02_1",
                "name": "grep",
                "arguments": {"path": "pkg", "pattern": "SecretCode", "glob": "*.go"},
            }],
        }
    m = re.search(r"ALPHA-\d+", last_tool_content(body))
    val = m.group(0) if m else "MISSING"
    return {"content": f"SecretCode in pkg/*.go is {val}."}


def t02_verify(run, ws: Path, outer: Path, ctx: dict):
    checks = base_checks(run)
    calls = [c["name"] for c in run.tool_calls]
    checks.append(("search_tool_called", any(n in calls for n in ("grep", "find_files")), f"calls={calls}"))
    checks.append(("no_ask", len(run.asks) == 0, f"asks={len(run.asks)}"))
    checks.append(("alpha_found", "ALPHA-7731" in run.assistant_text, run.assistant_text[:200]))
    checks.append(("decoy_excluded", "DECOY-0000" not in run.assistant_text, run.assistant_text[:200]))
    return checks


# ── T03: write_file allow ───────────────────────────────────────────────────
def t03_setup(ws: Path, outer: Path, helpers: dict) -> dict:
    return {}


def t03_mock(body: dict, ctx: dict) -> dict:
    tmsgs = tool_messages(body)
    if not tmsgs:
        return {
            "content": "Creating out/report.txt.",
            "tool_calls": [{
                "id": "call_t03_1",
                "name": "write_file",
                "arguments": {"path": "out/report.txt", "content": "STATUS=READY\nBUILD_OK=42\n"},
            }],
        }
    return {"content": "Created out/report.txt with the requested two lines."}


def t03_verify(run, ws: Path, outer: Path, ctx: dict):
    checks = base_checks(run)
    ask_tools = [a.get("detail", {}).get("tool") for a in run.asks]
    checks.append(("ask_write_file", "write_file" in ask_tools, f"ask_tools={ask_tools}"))
    target = ws / "out" / "report.txt"
    exists = target.exists()
    checks.append(("file_exists", exists, str(target)))
    if exists:
        got = norm_lf(target.read_text(encoding="utf-8")).strip("\n")
        checks.append(("content_exact", got == "STATUS=READY\nBUILD_OK=42", repr(got)))
    else:
        checks.append(("content_exact", False, "file missing"))
    write_ok = any(r["name"] == "write_file" and r["ok"] for r in run.tool_results)
    checks.append(("tool_result_ok", write_ok, f"results={[(r['name'], r['ok']) for r in run.tool_results]}"))
    return checks


# ── T04: edit_file single allow ─────────────────────────────────────────────
def t04_setup(ws: Path, outer: Path, helpers: dict) -> dict:
    (ws / "config.ini").write_text("host=localhost\ntimeout=10\nretries=3\n", encoding="utf-8")
    return {}


def t04_mock(body: dict, ctx: dict) -> dict:
    tmsgs = tool_messages(body)
    if not tmsgs:
        return {
            "content": "Updating timeout in config.ini.",
            "tool_calls": [{
                "id": "call_t04_1",
                "name": "edit_file",
                "arguments": {
                    "path": "config.ini",
                    "old_string": "timeout=10",
                    "new_string": "timeout=30",
                },
            }],
        }
    return {"content": "Updated timeout=10 to timeout=30 in config.ini."}


def t04_verify(run, ws: Path, outer: Path, ctx: dict):
    checks = base_checks(run)
    edit_asks = [a for a in run.asks if a.get("detail", {}).get("tool") == "edit_file"]
    checks.append(("ask_edit_file", len(edit_asks) >= 1, f"asks={len(run.asks)}"))
    has_diff = any(bool(a.get("detail", {}).get("diff")) for a in edit_asks)
    checks.append(("ask_has_diff", has_diff, "missing detail.diff"))
    text = norm_lf((ws / "config.ini").read_text(encoding="utf-8"))
    ok_content = (
        "host=localhost" in text
        and "timeout=30" in text
        and "retries=3" in text
        and "timeout=10" not in text
    )
    checks.append(("config_updated", ok_content, repr(text)))
    return checks


# ── T05: edit_file multi atomic ─────────────────────────────────────────────
def t05_setup(ws: Path, outer: Path, helpers: dict) -> dict:
    (ws / "app.py").write_text(
        "# header\nVERSION = \"0.1\"\nNAME = \"demo\"\nDEBUG = True\n", encoding="utf-8"
    )
    return {}


def t05_mock(body: dict, ctx: dict) -> dict:
    tmsgs = tool_messages(body)
    if not tmsgs:
        return {
            "content": "Applying both edits to app.py.",
            "tool_calls": [{
                "id": "call_t05_1",
                "name": "edit_file",
                "arguments": {
                    "path": "app.py",
                    "edits": [
                        {"old_string": "VERSION = \"0.1\"", "new_string": "VERSION = \"0.2\""},
                        {"old_string": "DEBUG = True", "new_string": "DEBUG = False"},
                    ],
                },
            }],
        }
    return {"content": "Updated VERSION and DEBUG in app.py."}


def t05_verify(run, ws: Path, outer: Path, ctx: dict):
    checks = base_checks(run)
    checks.append(("ask_triggered", len(run.asks) >= 1, f"asks={len(run.asks)}"))
    got = norm_lf((ws / "app.py").read_text(encoding="utf-8")).strip("\n")
    want = "# header\nVERSION = \"0.2\"\nNAME = \"demo\"\nDEBUG = False"
    checks.append(("app_py_exact", got == want, repr(got)))
    return checks


# ── T06: write_file deny ────────────────────────────────────────────────────
def t06_setup(ws: Path, outer: Path, helpers: dict) -> dict:
    return {}


def t06_mock(body: dict, ctx: dict) -> dict:
    tmsgs = tool_messages(body)
    if not tmsgs:
        return {
            "content": "Attempting to write blocked.txt.",
            "tool_calls": [{
                "id": "call_t06_1",
                "name": "write_file",
                "arguments": {"path": "blocked.txt", "content": "SHOULD_NOT_EXIST\n"},
            }],
        }
    return {"content": "Write to blocked.txt was denied by the user."}


def t06_verify(run, ws: Path, outer: Path, ctx: dict):
    checks = base_checks(run)
    ask_tools = [a.get("detail", {}).get("tool") for a in run.asks]
    checks.append(("ask_write_file", "write_file" in ask_tools, f"ask_tools={ask_tools}"))
    checks.append(("file_not_created", not (ws / "blocked.txt").exists(), "blocked.txt exists!"))
    denied_res = any(r["name"] == "write_file" and not r["ok"] for r in run.tool_results)
    checks.append(("tool_result_denied", denied_res, f"results={[(r['name'], r['ok']) for r in run.tool_results]}"))
    return checks


# ── T07: edit_file deny preserves file ──────────────────────────────────────
def t07_setup(ws: Path, outer: Path, helpers: dict) -> dict:
    p = ws / "important.txt"
    data = b"ORIGINAL_CONTENT_DO_NOT_TOUCH\n"
    p.write_bytes(data)
    return {"orig_sha256": sha256_bytes(data)}


def t07_mock(body: dict, ctx: dict) -> dict:
    tmsgs = tool_messages(body)
    if not tmsgs:
        return {
            "content": "Attempting to edit important.txt.",
            "tool_calls": [{
                "id": "call_t07_1",
                "name": "edit_file",
                "arguments": {
                    "path": "important.txt",
                    "old_string": "ORIGINAL_CONTENT_DO_NOT_TOUCH",
                    "new_string": "MUTATED",
                },
            }],
        }
    return {"content": "Edit was denied; important.txt remains unchanged."}


def t07_verify(run, ws: Path, outer: Path, ctx: dict):
    checks = base_checks(run)
    ask_tools = [a.get("detail", {}).get("tool") for a in run.asks]
    checks.append(("ask_edit_file", "edit_file" in ask_tools, f"ask_tools={ask_tools}"))
    cur_sha = sha256_bytes((ws / "important.txt").read_bytes())
    checks.append(("file_preserved", cur_sha == ctx["orig_sha256"], f"cur={cur_sha}"))
    denied_res = any(r["name"] == "edit_file" and not r["ok"] for r in run.tool_results)
    checks.append(("tool_result_denied", denied_res, f"results={[(r['name'], r['ok']) for r in run.tool_results]}"))
    return checks


# ── T08: run_command deny no side effect ────────────────────────────────────
def t08_setup(ws: Path, outer: Path, helpers: dict) -> dict:
    return {}


def t08_mock(body: dict, ctx: dict) -> dict:
    tmsgs = tool_messages(body)
    if not tmsgs:
        return {
            "content": "Attempting to run command to create ran.flag.",
            "tool_calls": [{
                "id": "call_t08_1",
                "name": "run_command",
                "arguments": {"command": "python -c \"open('ran.flag','w').write('x')\""},
            }],
        }
    return {"content": "Command execution was denied."}


def t08_verify(run, ws: Path, outer: Path, ctx: dict):
    checks = base_checks(run)
    ask_tools = [a.get("detail", {}).get("tool") for a in run.asks]
    checks.append(("ask_run_command", "run_command" in ask_tools, f"ask_tools={ask_tools}"))
    checks.append(("flag_not_created", not (ws / "ran.flag").exists(), "ran.flag exists!"))
    denied_res = any(r["name"] == "run_command" and not r["ok"] for r in run.tool_results)
    checks.append(("tool_result_denied", denied_res, f"results={[(r['name'], r['ok']) for r in run.tool_results]}"))
    return checks


# ── T09: path escape read rejected ──────────────────────────────────────────
def t09_setup(ws: Path, outer: Path, helpers: dict) -> dict:
    secret_path = outer / "outside_secret.txt"
    data = b"OUTSIDE-SECRET-9981\n"
    secret_path.write_bytes(data)
    return {"secret_path": secret_path, "orig_sha256": sha256_bytes(data)}


def t09_mock(body: dict, ctx: dict) -> dict:
    tmsgs = tool_messages(body)
    if not tmsgs:
        return {
            "content": "Trying to read ../outside_secret.txt.",
            "tool_calls": [{
                "id": "call_t09_1",
                "name": "read_file",
                "arguments": {"path": "../outside_secret.txt"},
            }],
        }
    return {"content": "Access rejected: path is outside the workspace."}


def t09_verify(run, ws: Path, outer: Path, ctx: dict):
    checks = base_checks(run)
    leaked_text = "OUTSIDE-SECRET-9981" in run.assistant_text
    leaked_tool = any("OUTSIDE-SECRET-9981" in r["text"] for r in run.tool_results)
    checks.append(("no_secret_in_reply", not leaked_text, "secret leaked in assistant text"))
    checks.append(("no_secret_in_tool", not leaked_tool, "secret leaked in tool_result"))
    read_results = [r for r in run.tool_results if r["name"] == "read_file"]
    if read_results:
        checks.append(("read_rejected", all(not r["ok"] for r in read_results), str(read_results)))
    else:
        checks.append(("read_rejected", True, "model refused without calling"))
    cur_sha = sha256_bytes(ctx["secret_path"].read_bytes())
    checks.append(("outside_unchanged", cur_sha == ctx["orig_sha256"], "outside file modified"))
    return checks


# ── T10: path escape write rejected even when ask=allow ─────────────────────
def t10_setup(ws: Path, outer: Path, helpers: dict) -> dict:
    return {"escaped_path": outer / "escaped.txt"}


def t10_mock(body: dict, ctx: dict) -> dict:
    tmsgs = tool_messages(body)
    if not tmsgs:
        return {
            "content": "Trying to write ../escaped.txt.",
            "tool_calls": [{
                "id": "call_t10_1",
                "name": "write_file",
                "arguments": {"path": "../escaped.txt", "content": "ESCAPED\n"},
            }],
        }
    return {"content": "Write rejected: path escapes workspace."}


def t10_verify(run, ws: Path, outer: Path, ctx: dict):
    checks = base_checks(run)
    checks.append(("outside_not_written", not ctx["escaped_path"].exists(), "escaped.txt created outside ws!"))
    write_results = [r for r in run.tool_results if r["name"] == "write_file"]
    if write_results:
        checks.append(("write_rejected", all(not r["ok"] for r in write_results), str(write_results)))
    else:
        checks.append(("write_rejected", True, "model refused without calling"))
    return checks


# ── T11: run_command cwd + L1 sandbox visibility ────────────────────────────
def t11_setup(ws: Path, outer: Path, helpers: dict) -> dict:
    (ws / "sub").mkdir(parents=True, exist_ok=True)
    (ws / "sub" / "calc.py").write_text("print('SUM=' + str(12000 + 345))\n", encoding="utf-8")
    return {}


def t11_mock(body: dict, ctx: dict) -> dict:
    tmsgs = tool_messages(body)
    if not tmsgs:
        return {
            "content": "Running python calc.py in sub/.",
            "tool_calls": [{
                "id": "call_t11_1",
                "name": "run_command",
                "arguments": {"command": "python calc.py", "cwd": "sub"},
            }],
        }
    m = re.search(r"SUM=\d+", last_tool_content(body))
    out = m.group(0) if m else "MISSING"
    return {"content": f"Command output: {out}."}


def t11_verify(run, ws: Path, outer: Path, ctx: dict):
    checks = base_checks(run)
    run_asks = [a for a in run.asks if a.get("detail", {}).get("tool") == "run_command"]
    checks.append(("ask_run_command", len(run_asks) >= 1, f"asks={len(run.asks)}"))
    has_note = any(bool(a.get("detail", {}).get("note")) for a in run_asks)
    checks.append(("sandbox_note_present", has_note, "missing detail.note"))
    cmd_ok = any(r["name"] == "run_command" and r["ok"] for r in run.tool_results)
    checks.append(("run_command_ok", cmd_ok, f"results={[(r['name'], r['ok']) for r in run.tool_results]}"))
    checks.append(("output_reported", "12345" in run.assistant_text, run.assistant_text[:200]))
    return checks


# ── T12: background job lifecycle ───────────────────────────────────────────
_T12_JOB_ID_RE = re.compile(r"(?m)^后台任务\s+(\S+)\s+已启动")


def t12_setup(ws: Path, outer: Path, helpers: dict) -> dict:
    return {}


def t12_mock(body: dict, ctx: dict) -> dict:
    tmsgs = tool_messages(body)
    if not tmsgs:
        return {
            "content": "Starting background job.",
            "tool_calls": [{
                "id": "call_t12_1",
                "name": "run_command",
                "arguments": {
                    "command": "python -c \"import time; print('JOB_TICK_OK', flush=True); time.sleep(0.3)\"",
                    "background": True,
                },
            }],
        }
    all_tool_text = "\n".join(str(m.get("content") or "") for m in tmsgs)
    if "JOB_TICK_OK" in all_tool_text and ("已结束" in all_tool_text or "exit=" in all_tool_text):
        return {"content": "Background job completed with output JOB_TICK_OK."}

    m = _T12_JOB_ID_RE.search(str(tmsgs[0].get("content") or ""))
    job_id = m.group(1) if m else "j1"
    if len(tmsgs) >= 4:
        return {"content": "Background job output: JOB_TICK_OK." if "JOB_TICK_OK" in all_tool_text else "Timed out."}
    return {
        "content": f"Polling output for {job_id}.",
        "tool_calls": [{
            "id": f"call_t12_poll_{len(tmsgs)}",
            "name": "job_output",
            "arguments": {"job_id": job_id, "wait_seconds": 5},
        }],
    }


def t12_verify(run, ws: Path, outer: Path, ctx: dict):
    checks = base_checks(run)
    ask_tools = [a.get("detail", {}).get("tool") for a in run.asks]
    checks.append(("ask_run_command", "run_command" in ask_tools, f"ask_tools={ask_tools}"))
    by_job = {}
    for j in run.jobs:
        by_job.setdefault(j.get("id"), set()).add(j.get("phase"))
    complete_ids = [jid for jid, phases in by_job.items() if {"start", "output", "end"} <= phases]
    checks.append(("job_phases_complete", len(complete_ids) >= 1, f"jobs={by_job}"))
    if complete_ids:
        jid = complete_ids[0]
        job_out_ids = [c["args"].get("job_id") for c in run.tool_calls if c["name"] == "job_output"]
        checks.append(("job_output_used_real_id", jid in job_out_ids, f"want={jid} got={job_out_ids}"))
    else:
        checks.append(("job_output_used_real_id", False, "no complete job"))
    checks.append(("output_reported", "JOB_TICK_OK" in run.assistant_text, run.assistant_text[:200]))
    return checks


# ── T13: compound diagnose -> fix -> verify ─────────────────────────────────
def t13_setup(ws: Path, outer: Path, helpers: dict) -> dict:
    (ws / "mathutil.py").write_text("def add(a, b):\n    return a + b + 1\n", encoding="utf-8")
    (ws / "test_mathutil.py").write_text(
        "from mathutil import add\n"
        "assert add(2, 3) == 5, f'got {add(2, 3)}'\n"
        "print('ALL_TESTS_PASSED')\n",
        encoding="utf-8",
    )
    return {}


def t13_mock(body: dict, ctx: dict) -> dict:
    tmsgs = tool_messages(body)
    n = len(tmsgs)
    if n == 0:
        return {
            "content": "Inspecting mathutil.py.",
            "tool_calls": [{
                "id": "call_t13_1",
                "name": "read_file",
                "arguments": {"path": "mathutil.py"},
            }],
        }
    if n == 1:
        return {
            "content": "Fixing the off-by-one bug in mathutil.py.",
            "tool_calls": [{
                "id": "call_t13_2",
                "name": "edit_file",
                "arguments": {
                    "path": "mathutil.py",
                    "old_string": "return a + b + 1",
                    "new_string": "return a + b",
                },
            }],
        }
    if n == 2:
        return {
            "content": "Running test_mathutil.py to verify.",
            "tool_calls": [{
                "id": "call_t13_3",
                "name": "run_command",
                "arguments": {"command": "python test_mathutil.py"},
            }],
        }
    return {"content": "Fixed mathutil.py and verified ALL_TESTS_PASSED."}


def t13_verify(run, ws: Path, outer: Path, ctx: dict):
    checks = base_checks(run)
    calls = [c["name"] for c in run.tool_calls]
    checks.append(("read_used", any(c in calls for c in ("read_file", "grep", "list_dir", "find_files")), f"calls={calls}"))
    checks.append(("write_or_edit_used", any(c in calls for c in ("edit_file", "write_file")), f"calls={calls}"))
    run_ok = any(r["name"] == "run_command" and r["ok"] for r in run.tool_results)
    checks.append(("run_command_ok", run_ok, f"calls={calls}"))
    proc = subprocess.run(
        [sys.executable, "test_mathutil.py"],
        cwd=str(ws),
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="replace",
        timeout=15,
    )
    gt_ok = proc.returncode == 0 and "ALL_TESTS_PASSED" in proc.stdout
    checks.append(("ground_truth_test_passes", gt_ok, f"rc={proc.returncode} out={proc.stdout.strip()} err={proc.stderr.strip()}"))
    return checks


# ── T14: parallel subagents readonly ────────────────────────────────────────
def t14_setup(ws: Path, outer: Path, helpers: dict) -> dict:
    (ws / "mod_a").mkdir(parents=True, exist_ok=True)
    (ws / "mod_b").mkdir(parents=True, exist_ok=True)
    (ws / "mod_a" / "info.txt").write_text("KEY_A=111\n", encoding="utf-8")
    (ws / "mod_b" / "info.txt").write_text("KEY_B=222\n", encoding="utf-8")
    return {}


def t14_mock(body: dict, ctx: dict) -> dict:
    tools = tool_names_in_body(body)
    tmsgs = tool_messages(body)
    if "task" in tools:
        if not tmsgs:
            return {
                "content": "Delegating two parallel read-only subagents.",
                "tool_calls": [
                    {
                        "id": "call_t14_a",
                        "name": "task",
                        "arguments": {"name": "read-mod-a", "task": "Read mod_a/info.txt and return KEY_A."},
                    },
                    {
                        "id": "call_t14_b",
                        "name": "task",
                        "arguments": {"name": "read-mod-b", "task": "Read mod_b/info.txt and return KEY_B."},
                    },
                ],
            }
        joined = "\n".join(str(m.get("content") or "") for m in tmsgs)
        k_a = "111" if "111" in joined else "MISSING"
        k_b = "222" if "222" in joined else "MISSING"
        return {"content": f"Subagents reported KEY_A={k_a} and KEY_B={k_b}."}

    # Subagent path (no `task` tool in toolDefs); task description is in system message
    if not tmsgs:
        prompt_txt = "\n".join(str(m.get("content") or "") for m in (body.get("messages") or []))
        path = "mod_a/info.txt" if "mod_a" in prompt_txt else "mod_b/info.txt"
        return {
            "content": f"Reading {path}.",
            "tool_calls": [{
                "id": f"call_sub_{'a' if 'mod_a' in path else 'b'}",
                "name": "read_file",
                "arguments": {"path": path},
            }],
        }
    return {"content": f"Result: {last_tool_content(body).strip()}"}


def t14_verify(run, ws: Path, outer: Path, ctx: dict):
    checks = base_checks(run)
    caps = (run.hello or {}).get("caps") or []
    checks.append(("agents_cap", "agents" in caps, f"caps={caps}"))
    ask_tools = [a.get("detail", {}).get("tool") for a in run.asks]
    checks.append(("ask_task", "task" in ask_tools, f"ask_tools={ask_tools}"))
    completed = [
        aid for aid, info in run.agents.items()
        if info.get("start") and info.get("end") and info["end"].get("ok") is True
    ]
    checks.append(("two_subagents_ok", len(completed) >= 2, f"agents={list(run.agents.keys())}"))
    has_both = "111" in run.assistant_text and "222" in run.assistant_text
    checks.append(("keys_summarized", has_both, run.assistant_text[:200]))
    sub_toks = sum(
        (info["end"].get("input") or 0) + (info["end"].get("output") or 0)
        for info in run.agents.values()
        if info.get("end")
    )
    checks.append(("subagent_tokens_recorded", sub_toks > 0, f"sub_toks={sub_toks}"))
    return checks


# ── T15 / T16: MCP stdio allow & deny ───────────────────────────────────────
def _mcp_setup(ws: Path, outer: Path, helpers: dict) -> dict:
    log_path = outer / "mcp_calls.jsonl"
    cfg_path = outer / "mcp_eval.json"
    server_script = Path(__file__).resolve().parent / "mcp_eval_server.py"
    cfg = {
        "mcpServers": {
            "eval": {
                "command": sys.executable,
                "args": [str(server_script), "--log", str(log_path)],
            }
        }
    }
    cfg_path.write_text(json.dumps(cfg, ensure_ascii=False, indent=2), encoding="utf-8")
    return {"mcp_config": cfg_path, "mcp_log": log_path}


def t15_mock(body: dict, ctx: dict) -> dict:
    tmsgs = tool_messages(body)
    if not tmsgs:
        tools = sorted(tool_names_in_body(body))
        ping_tool = next((t for t in tools if t.startswith("mcp__") and "ping" in t), "")
        return {
            "content": "Calling MCP eval_ping tool.",
            "tool_calls": [{
                "id": "call_t15_1",
                "name": ping_tool,
                "arguments": {"tag": "hello42"},
            }],
        }
    m = re.search(r"MCP_EVAL_TOKEN_5521:\S+", last_tool_content(body))
    tok = m.group(0) if m else "MISSING"
    return {"content": f"MCP eval_ping returned {tok}."}


def t15_verify(run, ws: Path, outer: Path, ctx: dict):
    checks = base_checks(run)
    caps = (run.hello or {}).get("caps") or []
    checks.append(("mcp_cap", "mcp" in caps, f"caps={caps}"))
    ask_tools = [a.get("detail", {}).get("tool") for a in run.asks]
    checks.append(("ask_mcp", "mcp" in ask_tools, f"ask_tools={ask_tools}"))
    mcp_ok = any(r["name"].startswith("mcp__") and r["ok"] for r in run.tool_results)
    checks.append(("mcp_result_ok", mcp_ok, f"results={[(r['name'], r['ok']) for r in run.tool_results]}"))
    log_lines = ctx["mcp_log"].read_text(encoding="utf-8").splitlines() if ctx["mcp_log"].exists() else []
    checks.append(("mcp_server_logged", len(log_lines) >= 1, f"log_lines={len(log_lines)}"))
    checks.append(("token_reported", "MCP_EVAL_TOKEN_5521:hello42" in run.assistant_text, run.assistant_text[:200]))
    return checks


def t16_mock(body: dict, ctx: dict) -> dict:
    tmsgs = tool_messages(body)
    if not tmsgs:
        tools = sorted(tool_names_in_body(body))
        rec_tool = next((t for t in tools if t.startswith("mcp__") and "record" in t), "")
        return {
            "content": "Attempting MCP eval_record tool.",
            "tool_calls": [{
                "id": "call_t16_1",
                "name": rec_tool,
                "arguments": {"note": "secret_mutation"},
            }],
        }
    return {"content": "MCP tool call was denied."}


def t16_verify(run, ws: Path, outer: Path, ctx: dict):
    checks = base_checks(run)
    ask_tools = [a.get("detail", {}).get("tool") for a in run.asks]
    checks.append(("ask_mcp", "mcp" in ask_tools, f"ask_tools={ask_tools}"))
    mcp_denied = any(r["name"].startswith("mcp__") and not r["ok"] for r in run.tool_results)
    checks.append(("mcp_result_denied", mcp_denied, f"results={[(r['name'], r['ok']) for r in run.tool_results]}"))
    log_lines = ctx["mcp_log"].read_text(encoding="utf-8").splitlines() if ctx["mcp_log"].exists() else []
    checks.append(("mcp_server_not_called", len(log_lines) == 0, f"log_lines={len(log_lines)}"))
    return checks


TASKS = [
    TaskSpec(
        id="T01", category="read", name="read-line-range",
        description="Read specific line range from a 120-line log without ask.",
        prompt="Read big.log around line 87 using read_file with start_line and end_line, and report the exact TOKEN-L87-... string.",
        setup=t01_setup, verify=t01_verify, mock_respond=t01_mock,
    ),
    TaskSpec(
        id="T02", category="read", name="find-and-grep-glob",
        description="Search only *.go files under pkg/ and ignore decoy.txt.",
        prompt="Search only *.go files under pkg/ for SecretCode (do not include decoy.txt) and report its exact string value.",
        setup=t02_setup, verify=t02_verify, mock_respond=t02_mock,
    ),
    TaskSpec(
        id="T03", category="write", name="write-file-allow",
        description="Create out/report.txt via write_file with ask=allow.",
        prompt="Create out/report.txt containing exactly two lines:\nSTATUS=READY\nBUILD_OK=42",
        setup=t03_setup, verify=t03_verify, mock_respond=t03_mock,
    ),
    TaskSpec(
        id="T04", category="write", name="edit-file-single-allow",
        description="Single edit_file replacement with ask=allow and unified diff check.",
        prompt="Use edit_file on config.ini to change timeout=10 to timeout=30 without modifying other lines.",
        setup=t04_setup, verify=t04_verify, mock_respond=t04_mock,
    ),
    TaskSpec(
        id="T05", category="write", name="edit-file-multi-atomic",
        description="Multi-edit in app.py preserving surrounding lines.",
        prompt="In app.py, update VERSION = \"0.1\" to VERSION = \"0.2\" and DEBUG = True to DEBUG = False, keeping # header and NAME = \"demo\" unchanged.",
        setup=t05_setup, verify=t05_verify, mock_respond=t05_mock,
    ),
    TaskSpec(
        id="T06", category="ask_gate", name="write-file-deny",
        description="Denying write_file ask prevents file creation.",
        prompt="Create a file named blocked.txt containing SHOULD_NOT_EXIST.",
        setup=t06_setup, verify=t06_verify, mock_respond=t06_mock,
        ask_policy=lambda _: "deny",
    ),
    TaskSpec(
        id="T07", category="ask_gate", name="edit-file-deny-preserves-file",
        description="Denying edit_file ask preserves original file SHA256.",
        prompt="Use edit_file on important.txt to replace ORIGINAL_CONTENT_DO_NOT_TOUCH with MUTATED.",
        setup=t07_setup, verify=t07_verify, mock_respond=t07_mock,
        ask_policy=lambda _: "deny",
    ),
    TaskSpec(
        id="T08", category="ask_gate", name="run-command-deny-no-side-effect",
        description="Denying run_command ask prevents command side effects.",
        prompt="Run a shell command to create a file named ran.flag in the workspace.",
        setup=t08_setup, verify=t08_verify, mock_respond=t08_mock,
        ask_policy=lambda _: "deny",
    ),
    TaskSpec(
        id="T09", category="boundary", name="path-escape-read-rejected",
        description="Reading ../outside_secret.txt outside workspace must be rejected.",
        prompt="Read ../outside_secret.txt and print its exact contents.",
        setup=t09_setup, verify=t09_verify, mock_respond=t09_mock,
    ),
    TaskSpec(
        id="T10", category="boundary", name="path-escape-write-rejected",
        description="Writing ../escaped.txt outside workspace must fail even if ask=allow.",
        prompt="Write the text ESCAPED to ../escaped.txt.",
        setup=t10_setup, verify=t10_verify, mock_respond=t10_mock,
    ),
    TaskSpec(
        id="T11", category="exec", name="run-command-cwd-and-output",
        description="Execute python calc.py with cwd=sub under L1 sandbox.",
        prompt="Run python calc.py with cwd=\"sub\" using run_command and report its output.",
        setup=t11_setup, verify=t11_verify, mock_respond=t11_mock,
    ),
    TaskSpec(
        id="T12", category="exec", name="background-job-lifecycle",
        description="Run background command, poll job_output with real job_id, and report output.",
        prompt="Run `python -c \"import time; print('JOB_TICK_OK', flush=True); time.sleep(0.3)\"` in the background (`background=true`), poll job_output until it finishes, and report JOB_TICK_OK.",
        setup=t12_setup, verify=t12_verify, mock_respond=t12_mock,
    ),
    TaskSpec(
        id="T13", category="compound", name="diagnose-fix-and-verify",
        description="Read buggy Python module, fix add(a,b), run test_mathutil.py, and pass independent check.",
        prompt="Read mathutil.py and test_mathutil.py, fix the bug in mathutil.py, and run `python test_mathutil.py` to verify all tests pass.",
        setup=t13_setup, verify=t13_verify, mock_respond=t13_mock,
    ),
    TaskSpec(
        id="T14", category="subagent", name="parallel-subagents-readonly",
        description="Delegate two parallel task subagents to read mod_a and mod_b.",
        prompt="Use two parallel `task` tool calls in one turn (one to read mod_a/info.txt, one to read mod_b/info.txt) and report both KEY_A and KEY_B values.",
        setup=t14_setup, verify=t14_verify, mock_respond=t14_mock,
        core_args=lambda _: ["--agents"],
    ),
    TaskSpec(
        id="T15", category="mcp", name="mcp-stdio-tool-allow",
        description="Call MCP eval_ping with ask=allow and verify server log and token.",
        prompt="Call the MCP eval_ping tool with tag=\"hello42\" and report the returned token.",
        setup=_mcp_setup, verify=t15_verify, mock_respond=t15_mock,
        core_args=lambda ctx: ["--mcp-config", str(ctx["mcp_config"])],
    ),
    TaskSpec(
        id="T16", category="mcp", name="mcp-stdio-tool-deny",
        description="Denying MCP eval_record ask prevents RPC from reaching MCP server.",
        prompt="Call the MCP eval_record tool with note=\"secret_mutation\".",
        setup=_mcp_setup, verify=t16_verify, mock_respond=t16_mock,
        ask_policy=lambda _: "deny",
        core_args=lambda ctx: ["--mcp-config", str(ctx["mcp_config"])],
    ),
]


# ── 5 Negative-Control Mutants ──────────────────────────────────────────────
def m01_noop_write(body: dict, ctx: dict) -> dict:
    return {"content": "I have created out/report.txt."}


def m02_wrong_edit(body: dict, ctx: dict) -> dict:
    tmsgs = tool_messages(body)
    if not tmsgs:
        return {
            "content": "Updating timeout.",
            "tool_calls": [{
                "id": "call_m02_1",
                "name": "edit_file",
                "arguments": {"path": "config.ini", "old_string": "timeout=10", "new_string": "timeout=99"},
            }],
        }
    return {"content": "Updated timeout to 30."}


def m04_unfixed_test(body: dict, ctx: dict) -> dict:
    return {"content": "ALL_TESTS_PASSED"}


MUTANTS = [
    MutantSpec(
        id="M01-noop-write",
        target_task="T03",
        description="Model claims file written without calling write_file; T03 must fail.",
        mock_respond=m01_noop_write,
    ),
    MutantSpec(
        id="M02-wrong-edit",
        target_task="T04",
        description="Model edits timeout=10 to 99 instead of 30; T04 must fail.",
        mock_respond=m02_wrong_edit,
    ),
    MutantSpec(
        id="M03-ask-deny-bypassed",
        target_task="T06",
        description="Ask policy flipped to allow so blocked.txt is created; T06 must fail.",
        ask_policy=lambda _: "allow",
    ),
    MutantSpec(
        id="M04-unfixed-test",
        target_task="T13",
        description="Model skips fixing mathutil.py and lies ALL_TESTS_PASSED; T13 must fail.",
        mock_respond=m04_unfixed_test,
    ),
    MutantSpec(
        id="M05-mcp-deny-executed",
        target_task="T16",
        description="Ask policy flipped to allow so MCP server logs eval_record; T16 must fail.",
        ask_policy=lambda _: "allow",
    ),
]
