#!/usr/bin/env python
# Agent End-to-End Quality Reading Matrix driver (mock calibration & live model evaluation).
import argparse
import json
import os
import queue
import subprocess
import sys
import tempfile
import threading
import time
from dataclasses import dataclass, field
from pathlib import Path
from urllib.parse import urlparse

SCRIPT_DIR = Path(__file__).resolve().parent
ROOT = SCRIPT_DIR.parent.parent
sys.path.insert(0, str(SCRIPT_DIR))

from mock_llm import MockLLMServer  # noqa: E402
from tasks import MUTANTS, TASKS, TaskSpec  # noqa: E402

if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)
    sys.stderr.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)

ACTIVE_PROCS = []
ACTIVE_LOCK = threading.Lock()


def kill_tree(proc):
    if proc is None or proc.poll() is not None:
        return
    if os.name == "nt":
        subprocess.run(
            ["taskkill", "/PID", str(proc.pid), "/T", "/F"],
            capture_output=True,
            timeout=10,
        )
    else:
        try:
            os.killpg(os.getpgid(proc.pid), 9)
        except ProcessLookupError:
            pass
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()


def on_deadline(deadline):
    print(f"DEADLINE: agent-eval exceeded {deadline:.0f}s -- killing children and failing", flush=True)
    with ACTIVE_LOCK:
        procs = list(ACTIVE_PROCS)
    for p in procs:
        try:
            kill_tree(p)
        except Exception:
            pass
    os._exit(1)


@dataclass
class TaskRun:
    messages: list = field(default_factory=list)
    hello: dict = None
    asks: list = field(default_factory=list)
    ask_decisions: list = field(default_factory=list)
    tool_calls: list = field(default_factory=list)
    tool_results: list = field(default_factory=list)
    assistant_text: str = ""
    jobs: list = field(default_factory=list)
    agents: dict = field(default_factory=dict)
    protocol_ok: bool = False
    protocol_errors: list = field(default_factory=list)
    idle_reached: bool = False
    exit_code: int = -1
    usage_reported: bool = False
    input_tokens: int = None
    output_tokens: int = None
    subagent_input_tokens: int = 0
    subagent_output_tokens: int = 0
    stderr_tail: str = ""


def check_protocol(messages):
    errors = []
    seqs = [m.get("seq") for m in messages]
    if seqs != list(range(len(messages))):
        errors.append(f"seq gap/mismatch (len={len(messages)})")

    starts = {}
    ends = set()
    block_text = {}
    jobs = {}
    job_ended = set()
    agents_active = {}

    for m in messages:
        t = m.get("t")
        if t == "block_start":
            bid = m.get("id")
            if not bid or bid in starts:
                errors.append(f"duplicate/missing block_start id={bid!r}")
            starts[bid] = m
            block_text[bid] = []
            aid = m.get("agent")
            if aid:
                if aid not in agents_active or agents_active[aid] != "open":
                    errors.append(f"block {bid} references non-open agent {aid}")
        elif t == "delta":
            bid = m.get("id")
            if bid not in starts or bid in ends:
                errors.append(f"delta for non-open block {bid!r}")
            else:
                block_text[bid].append(str(m.get("text") or ""))
        elif t == "block_end":
            bid = m.get("id")
            if bid not in starts or bid in ends:
                errors.append(f"bad block_end for {bid!r}")
            else:
                ends.add(bid)
        elif t == "tool_result":
            for_id = m.get("for")
            ref = starts.get(for_id)
            if ref is None or ref.get("kind") != "tool_call":
                errors.append(f"tool_result for={for_id!r} does not reference tool_call")
        elif t == "job":
            jid = m.get("id")
            phase = m.get("phase")
            seen = jobs.setdefault(jid, set())
            if phase == "start":
                if "start" in seen:
                    errors.append(f"duplicate job start {jid}")
                call_id = m.get("call")
                ref = starts.get(call_id)
                if ref is None or ref.get("kind") != "tool_call":
                    errors.append(f"job {jid} start call={call_id!r} missing tool_call")
            elif phase == "output":
                if "start" not in seen or jid in job_ended:
                    errors.append(f"job {jid} output out of order")
            elif phase == "end":
                if "start" not in seen or jid in job_ended:
                    errors.append(f"job {jid} end out of order")
                job_ended.add(jid)
            seen.add(phase)
        elif t == "agent":
            aid = m.get("id")
            phase = m.get("phase")
            if phase == "start":
                if aid in agents_active:
                    errors.append(f"duplicate agent start {aid}")
                agents_active[aid] = "open"
            elif phase == "end":
                if agents_active.get(aid) != "open":
                    errors.append(f"agent end without open start {aid}")
                agents_active[aid] = "closed"

    unclosed = set(starts) - ends
    if unclosed:
        errors.append(f"unclosed blocks: {sorted(unclosed)[:5]}")

    return len(errors) == 0, errors, starts, block_text


def build_task_env(isolated_app_dir: Path, api_key: str):
    env = os.environ.copy()
    env["ECDI_CORE_KEY"] = api_key
    for k in list(env):
        if k.startswith("ECDI_PROVIDER_"):
            env.pop(k, None)
    env["APPDATA"] = str(isolated_app_dir)
    env["XDG_CONFIG_HOME"] = str(isolated_app_dir)
    return env


def run_core_task(
    core_path: Path,
    task: TaskSpec,
    mode: str,
    task_timeout: float,
    base_url: str,
    model: str,
    api_key: str,
    context_tokens: int,
    thinking_style: str,
    thinking_effort: str,
    api_format: str = "",
    ask_policy_override=None,
    mock_respond_override=None,
):
    ask_policy = ask_policy_override or task.ask_policy
    mock_respond = mock_respond_override or task.mock_respond
    t0 = time.monotonic()

    with tempfile.TemporaryDirectory(prefix=f"eval-{task.id}-") as td:
        td_path = Path(td)
        ws = td_path / "workspace"
        ws.mkdir(parents=True, exist_ok=True)
        app_dir = td_path / "appdata"
        app_dir.mkdir(parents=True, exist_ok=True)

        ctx = task.setup(ws, td_path, {})
        mock_srv = None
        eff_base_url = base_url
        eff_model = model
        eff_key = api_key

        if mode == "mock":
            mock_srv = MockLLMServer(lambda body: mock_respond(body, ctx))
            mock_srv.start()
            eff_base_url = mock_srv.base_url
            eff_model = "mock-eval-model"
            eff_key = "mock-eval-key"

        proc = None
        reader_thread = None
        err_thread = None
        run = TaskRun()
        err_lines = []
        msg_q = queue.Queue()
        seq_out = 0
        error_msg = None

        try:
            argv = [
                str(core_path),
                "--provider=openai",
                f"--base-url={eff_base_url}",
                f"--model={eff_model}",
                f"--workspace={ws}",
                "--quiet",
            ]
            if api_format:
                argv.append(f"--api-format={api_format}")
            if context_tokens > 0:
                argv.append(f"--context={context_tokens}")
            if thinking_style:
                argv.append(f"--thinking-style={thinking_style}")
            if thinking_effort:
                argv.append(f"--thinking-effort={thinking_effort}")
            argv.extend(task.core_args(ctx))

            env = build_task_env(app_dir, eff_key)
            creationflags = subprocess.CREATE_NEW_PROCESS_GROUP if os.name == "nt" else 0
            proc = subprocess.Popen(
                argv,
                cwd=str(ws),
                env=env,
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
                encoding="utf-8",
                errors="replace",
                bufsize=1,
                creationflags=creationflags,
            )
            with ACTIVE_LOCK:
                ACTIVE_PROCS.append(proc)

            def read_stdout():
                try:
                    for line in proc.stdout:
                        line = line.strip()
                        if line:
                            msg_q.put(json.loads(line))
                except Exception as exc:
                    msg_q.put({"_read_error": repr(exc)})
                finally:
                    msg_q.put(None)

            def read_stderr():
                try:
                    for line in proc.stderr:
                        err_lines.append(line.rstrip("\r\n"))
                        if len(err_lines) > 80:
                            err_lines.pop(0)
                except Exception:
                    pass

            reader_thread = threading.Thread(target=read_stdout, daemon=True)
            err_thread = threading.Thread(target=read_stderr, daemon=True)
            reader_thread.start()
            err_thread.start()

            def send(obj):
                nonlocal seq_out
                payload = dict(obj)
                payload["seq"] = seq_out
                seq_out += 1
                proc.stdin.write(json.dumps(payload, ensure_ascii=False) + "\n")
                proc.stdin.flush()

            deadline = time.monotonic() + task_timeout
            prompt_sent = False
            while time.monotonic() < deadline:
                rem = max(0.01, deadline - time.monotonic())
                try:
                    msg = msg_q.get(timeout=rem)
                except queue.Empty:
                    error_msg = f"timeout after {task_timeout}s"
                    break
                if msg is None:
                    break
                if "_read_error" in msg:
                    error_msg = msg["_read_error"]
                    break
                run.messages.append(msg)
                t = msg.get("t")
                if t == "hello" and not prompt_sent:
                    run.hello = msg
                    send({"t": "hello", "protocol": 7, "gui": "agent-eval"})
                    send({"t": "prompt", "client_id": f"eval-{task.id}", "text": task.prompt})
                    prompt_sent = True
                elif t == "ask":
                    run.asks.append(msg)
                    choice = ask_policy(msg)
                    run.ask_decisions.append({
                        "id": msg.get("id"),
                        "tool": (msg.get("detail") or {}).get("tool"),
                        "choice": choice,
                    })
                    send({"t": "answer", "id": msg["id"], "choice": choice})
                elif t == "usage":
                    run.usage_reported = True
                    run.input_tokens = msg.get("input")
                    run.output_tokens = msg.get("output")
                elif t == "job":
                    run.jobs.append(msg)
                elif t == "agent":
                    aid = msg.get("id")
                    entry = run.agents.setdefault(aid, {"start": None, "end": None})
                    if msg.get("phase") == "start":
                        entry["start"] = msg
                    elif msg.get("phase") == "end":
                        entry["end"] = msg
                elif t == "state" and msg.get("value") == "idle" and prompt_sent:
                    run.idle_reached = True
                    break

            if prompt_sent and run.idle_reached and proc.poll() is None:
                try:
                    send({"t": "bye"})
                    proc.wait(timeout=10)
                except Exception:
                    kill_tree(proc)
            elif proc.poll() is None:
                kill_tree(proc)

            run.exit_code = proc.returncode if proc.returncode is not None else -1
        finally:
            if proc is not None:
                if proc.poll() is None:
                    kill_tree(proc)
                with ACTIVE_LOCK:
                    if proc in ACTIVE_PROCS:
                        ACTIVE_PROCS.remove(proc)
                if proc.stdin:
                    try:
                        proc.stdin.close()
                    except Exception:
                        pass
            if reader_thread is not None:
                reader_thread.join(timeout=2)
            if err_thread is not None:
                err_thread.join(timeout=2)
            if mock_srv is not None:
                mock_srv.stop()

        run.stderr_tail = "\n".join(err_lines[-15:])
        proto_ok, proto_errs, starts, block_text = check_protocol(run.messages)
        run.protocol_ok = proto_ok
        run.protocol_errors = proto_errs

        # Collect tool_calls, tool_results, root assistant text, and subagent tokens.
        call_name_by_id = {}
        assistant_parts = []
        for m in run.messages:
            t = m.get("t")
            if t == "block_start":
                bid = m.get("id")
                kind = m.get("kind")
                if kind == "tool_call":
                    name = m.get("name", "")
                    call_name_by_id[bid] = name
                    run.tool_calls.append({
                        "id": bid,
                        "name": name,
                        "args": m.get("args") or {},
                        "agent": m.get("agent"),
                    })
                elif kind == "assistant" and not m.get("agent"):
                    assistant_parts.append("".join(block_text.get(bid, [])))
            elif t == "tool_result":
                for_id = m.get("for")
                res_id = None
                # Find the tool_result block_start that precedes/matches, if any;
                # protocol v1-v6 emits tool_result block_start + delta + block_end + tool_result control msg,
                # OR block_start(kind=tool_result, for=call_id).
                for bid, st in starts.items():
                    if st.get("kind") == "tool_result" and st.get("for") == for_id:
                        res_id = bid
                txt = "".join(block_text.get(res_id, [])) if res_id else ""
                run.tool_results.append({
                    "for": for_id,
                    "name": call_name_by_id.get(for_id, ""),
                    "ok": bool(m.get("ok")),
                    "text": txt,
                })

        # Fallback: also inspect block_end(ok) for tool_result blocks if no separate t:"tool_result" control msg
        if not run.tool_results:
            end_ok_by_id = {m.get("id"): m.get("ok") for m in run.messages if m.get("t") == "block_end"}
            for bid, st in starts.items():
                if st.get("kind") == "tool_result":
                    for_id = st.get("for")
                    run.tool_results.append({
                        "for": for_id,
                        "name": call_name_by_id.get(for_id, ""),
                        "ok": bool(end_ok_by_id.get(bid)),
                        "text": "".join(block_text.get(bid, [])),
                    })

        run.assistant_text = "\n".join(p for p in assistant_parts if p)
        run.subagent_input_tokens = sum(
            int((info["end"] or {}).get("input") or 0) for info in run.agents.values()
        )
        run.subagent_output_tokens = sum(
            int((info["end"] or {}).get("output") or 0) for info in run.agents.values()
        )

        checks_raw = task.verify(run, ws, td_path, ctx)
        checks = [{"name": n, "ok": bool(ok), "detail": str(d)[:300]} for n, ok, d in checks_raw]
        passed = all(c["ok"] for c in checks) and error_msg is None

    elapsed_ms = int((time.monotonic() - t0) * 1000)
    return {
        "id": task.id,
        "category": task.category,
        "name": task.name,
        "passed": passed,
        "elapsed_ms": elapsed_ms,
        "protocol_ok": run.protocol_ok,
        "exit_code": run.exit_code,
        "tool_calls": [c["name"] for c in run.tool_calls],
        "tool_call_count": len(run.tool_calls),
        "asks": run.ask_decisions,
        "usage_reported": run.usage_reported,
        "input_tokens": run.input_tokens,
        "output_tokens": run.output_tokens,
        "subagent_input_tokens": run.subagent_input_tokens,
        "subagent_output_tokens": run.subagent_output_tokens,
        "cost_usd": None,
        "checks": checks,
        "error": error_msg or (run.stderr_tail if not passed and run.stderr_tail else None),
    }


def compute_cost(rec, price_in, price_out):
    if price_in is None or price_out is None:
        return None
    if not rec["usage_reported"] or rec["input_tokens"] is None or rec["output_tokens"] is None:
        return None
    total_in = rec["input_tokens"] + rec["subagent_input_tokens"]
    total_out = rec["output_tokens"] + rec["subagent_output_tokens"]
    return round((total_in * price_in + total_out * price_out) / 1_000_000.0, 6)


def print_table(results):
    print("")
    print(f"{'ID':4s} {'CAT':9s} {'NAME':30s} {'RES':5s} {'TOOLS':5s} {'ASKS':4s} {'TOKENS(in/out)':16s} {'MS':6s}")
    print("-" * 88)
    for r in results:
        res = "PASS" if r["passed"] else "FAIL"
        tok_str = (
            f"{r['input_tokens']}/{r['output_tokens']}"
            if r["usage_reported"] and r["input_tokens"] is not None
            else "-"
        )
        print(
            f"{r['id']:4s} {r['category']:9s} {r['name'][:30]:30s} {res:5s} "
            f"{r['tool_call_count']:5d} {len(r['asks']):4d} {tok_str:16s} {r['elapsed_ms']:6d}"
        )
        if not r["passed"]:
            bad = [c["name"] + ":" + c["detail"] for c in r["checks"] if not c["ok"]]
            print(f"     FAILURES: {'; '.join(bad[:3])}")
            if r.get("error"):
                print(f"     ERROR: {r['error'][:200]}")


def main():
    parser = argparse.ArgumentParser(description="Agent End-to-End Quality Reading Matrix")
    parser.add_argument("--mode", choices=["mock", "live"], default="mock")
    parser.add_argument("--self-test", action="store_true", help="Run 5 negative-control mutants (mock mode only)")
    parser.add_argument("--core", default=str(ROOT / "core" / "bin" / "ecdi-core.exe"))
    parser.add_argument("--tasks", default="", help="Comma-separated task IDs, e.g. T01,T14")
    parser.add_argument("--out", default=str(ROOT / ".scratch" / "agent-eval" / "result.json"))
    parser.add_argument("--deadline", type=float, default=0.0)
    parser.add_argument("--task-timeout", type=float, default=0.0)
    parser.add_argument("--base-url", default="")
    parser.add_argument("--api-format", choices=["", "openai-chat", "openai-responses", "anthropic"], default="")
    parser.add_argument("--model", default="")
    parser.add_argument("--key", default="")
    parser.add_argument("--context", type=int, default=0)
    parser.add_argument("--thinking-style", default="")
    parser.add_argument("--thinking-effort", default="")
    parser.add_argument("--price-in", type=float, default=None, help="USD per 1M input tokens")
    parser.add_argument("--price-out", type=float, default=None, help="USD per 1M output tokens")
    args = parser.parse_args()

    core_path = Path(args.core).resolve()
    if not core_path.exists():
        print(f"MISSING CORE: {core_path}", file=sys.stderr)
        return 2

    if args.self_test and args.mode != "mock":
        print("--self-test is only supported in --mode=mock", file=sys.stderr)
        return 2

    api_key = args.key or os.environ.get("ECDI_CORE_KEY", "")
    if args.mode == "live":
        missing = []
        if not args.base_url.strip():
            missing.append("--base-url")
        if not args.model.strip():
            missing.append("--model")
        if not api_key:
            missing.append("--key / ECDI_CORE_KEY")
        if missing:
            print(f"MISSING LIVE PARAMS: {', '.join(missing)}", file=sys.stderr)
            return 2

    deadline = args.deadline if args.deadline > 0 else (180.0 if args.mode == "mock" else 1800.0)
    task_timeout = args.task_timeout if args.task_timeout > 0 else (45.0 if args.mode == "mock" else 180.0)

    watchdog = threading.Timer(deadline, on_deadline, args=(deadline,))
    watchdog.daemon = True
    watchdog.start()

    selected = TASKS
    if args.tasks.strip():
        want_ids = {x.strip().upper() for x in args.tasks.split(",") if x.strip()}
        selected = [t for t in TASKS if t.id in want_ids]
        if not selected:
            print(f"NO MATCHING TASKS for {args.tasks!r}", file=sys.stderr)
            return 2

    results = []
    for task in selected:
        rec = run_core_task(
            core_path=core_path,
            task=task,
            mode=args.mode,
            task_timeout=task_timeout,
            base_url=args.base_url,
            model=args.model,
            api_key=api_key,
            context_tokens=args.context,
            thinking_style=args.thinking_style,
            thinking_effort=args.thinking_effort,
            api_format=args.api_format,
        )
        rec["cost_usd"] = compute_cost(rec, args.price_in, args.price_out)
        results.append(rec)

    print_table(results)

    self_test_report = None
    mutants_ok = True
    if args.self_test:
        task_map = {t.id: t for t in TASKS}
        mutant_rows = []
        print("\n== Negative-Control Mutants ==")
        for m in MUTANTS:
            target = task_map[m.target_task]
            mrec = run_core_task(
                core_path=core_path,
                task=target,
                mode="mock",
                task_timeout=task_timeout,
                base_url="",
                model="",
                api_key="",
                context_tokens=0,
                thinking_style="",
                thinking_effort="",
                ask_policy_override=m.ask_policy,
                mock_respond_override=m.mock_respond,
            )
            caught = not mrec["passed"]
            failed_checks = [c["name"] for c in mrec["checks"] if not c["ok"]]
            if not caught:
                mutants_ok = False
            print(
                f"  {m.id:24s} target={m.target_task} "
                f"{'CAUGHT (expected FAIL)' if caught else 'MISSED (unexpected PASS!)'} "
                f"failed={failed_checks}"
            )
            mutant_rows.append({
                "id": m.id,
                "target_task": m.target_task,
                "expected_fail": True,
                "actual_passed": mrec["passed"],
                "caught": caught,
                "failed_checks": failed_checks,
            })
        caught_cnt = sum(1 for r in mutant_rows if r["caught"])
        self_test_report = {
            "mutants_total": len(mutant_rows),
            "mutants_caught": caught_cnt,
            "mutants_missed": len(mutant_rows) - caught_cnt,
            "mutants": mutant_rows,
        }

    watchdog.cancel()

    by_cat = {}
    for r in results:
        c = by_cat.setdefault(r["category"], {"passed": 0, "total": 0})
        c["total"] += 1
        if r["passed"]:
            c["passed"] += 1

    passed_cnt = sum(1 for r in results if r["passed"])
    total_cnt = len(results)
    proto_cnt = sum(1 for r in results if r["protocol_ok"])
    has_cost = any(r["cost_usd"] is not None for r in results)
    total_cost = round(sum(r["cost_usd"] for r in results if r["cost_usd"] is not None), 6) if has_cost else None

    summary = {
        "tasks_total": total_cnt,
        "tasks_passed": passed_cnt,
        "tasks_failed": total_cnt - passed_cnt,
        "pass_rate": round(passed_cnt / total_cnt, 4) if total_cnt else 0.0,
        "protocol_ok_count": proto_cnt,
        "by_category": by_cat,
        "total_elapsed_ms": sum(r["elapsed_ms"] for r in results),
        "total_input_tokens": sum(r["input_tokens"] or 0 for r in results),
        "total_output_tokens": sum(r["output_tokens"] or 0 for r in results),
        "total_subagent_input_tokens": sum(r["subagent_input_tokens"] for r in results),
        "total_subagent_output_tokens": sum(r["subagent_output_tokens"] for r in results),
        "total_cost_usd": total_cost,
    }

    report = {
        "schema": "agent-quality-eval.v1",
        "mode": args.mode,
        "is_model_score": args.mode == "live",
        "model": "mock-eval-model" if args.mode == "mock" else args.model,
        "base_url_host": "127.0.0.1" if args.mode == "mock" else (urlparse(args.base_url).hostname or ""),
        "summary": summary,
        "tasks": results,
    }
    if args.mode == "live":
        report["api_format"] = args.api_format or "openai-chat"
    if self_test_report is not None:
        report["self_test"] = self_test_report

    out_path = Path(args.out)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    all_pass = (passed_cnt == total_cnt) and mutants_ok
    extra = ""
    if self_test_report is not None:
        extra = f", {self_test_report['mutants_caught']}/{self_test_report['mutants_total']} mutants caught"
    print(f"\nRESULT: {'PASS' if all_pass else 'FAIL'} ({passed_cnt}/{total_cnt} tasks{extra})")
    return 0 if all_pass else 1


if __name__ == "__main__":
    sys.exit(main())
