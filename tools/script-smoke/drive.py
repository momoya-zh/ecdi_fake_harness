#!/usr/bin/env python
# 真二进制 script provider 冒烟：无 key、真工具、真 ask、真后台作业。
# Go 单测构造 session，覆盖不到 main() 的参数校验与 os/exec 启动边界；本脚本补这一段。
# 用法：python tools/script-smoke/drive.py [--core core/bin/ecdi-core.exe]
# 产物：.scratch/script-smoke/result.json（gitignored）
import argparse
import json
import os
import queue
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
SMOKE = ROOT / ".scratch" / "script-smoke"
RESULT = SMOKE / "result.json"
CHECKS = []
FAILS = []


def check(name, ok, detail=""):
    CHECKS.append({"check": name, "ok": bool(ok), "detail": str(detail)[:500]})
    if not ok:
        FAILS.append(name)
    print(("PASS " if ok else "FAIL ") + name + (" | " + str(detail)[:240] if detail else ""), flush=True)
    return bool(ok)


def require(name, ok, detail=""):
    if not check(name, ok, detail):
        raise RuntimeError(name + ": " + str(detail))


def clean_env():
    env = os.environ.copy()
    env.pop("ECDI_CORE_KEY", None)
    for key in list(env):
        if key.startswith("ECDI_PROVIDER_"):
            env.pop(key, None)
    return env


def kill_tree(proc):
    if proc.poll() is not None:
        return
    if os.name == "nt":
        subprocess.run(["taskkill", "/PID", str(proc.pid), "/T", "/F"],
                       capture_output=True, timeout=10)
    else:
        try:
            os.killpg(os.getpgid(proc.pid), 9)
        except ProcessLookupError:
            pass
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()


class CoreSession:
    def __init__(self, core, scenario, workspace):
        self.proc = subprocess.Popen(
            [str(core), "--provider=script", "--script=" + scenario,
             "--workspace=" + str(workspace), "--quiet"],
            cwd=ROOT, env=clean_env(), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, text=True, encoding="utf-8", errors="replace",
            bufsize=1)
        self.q = queue.Queue()
        self.messages = []
        self.seq = 0
        self.thread = threading.Thread(target=self._read, daemon=True)
        self.thread.start()

    def _read(self):
        try:
            for line in self.proc.stdout:
                line = line.strip()
                if line:
                    self.q.put(json.loads(line))
        finally:
            self.q.put(None)

    def send(self, payload):
        payload = dict(payload)
        payload["seq"] = self.seq
        self.seq += 1
        self.proc.stdin.write(json.dumps(payload, ensure_ascii=False) + "\n")
        self.proc.stdin.flush()

    def recv_until(self, predicate, timeout=30):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            try:
                item = self.q.get(timeout=max(0.01, deadline - time.monotonic()))
            except queue.Empty as exc:
                raise TimeoutError("timed out waiting for core message") from exc
            if item is None:
                raise RuntimeError("core stdout closed; stderr=" + self.stderr())
            self.messages.append(item)
            if predicate(item):
                return item
        raise TimeoutError("timed out waiting for core message")

    def stderr(self):
        if self.proc.poll() is None:
            return "(still running)"
        return (self.proc.stderr.read() or "").strip()

    def finish(self):
        try:
            self.send({"t": "bye"})
            self.proc.wait(timeout=10)
        except Exception:
            kill_tree(self.proc)
        finally:
            self.thread.join(timeout=2)
            if self.proc.stdin:
                self.proc.stdin.close()


def protocol_checks(label, messages):
    seq_ok = [m.get("seq") for m in messages] == list(range(len(messages)))
    check(label + "-seq-continuous", seq_ok, "messages=%d" % len(messages))
    starts = {}
    ends = {}
    deltas_ok = True
    refs_ok = True
    jobs = {}
    job_order_ok = True
    for m in messages:
        t = m.get("t")
        if t == "block_start":
            bid = m.get("id")
            if bid in starts:
                deltas_ok = False
            starts[bid] = m
        elif t == "block_end":
            bid = m.get("id")
            if bid not in starts or bid in ends:
                deltas_ok = False
            ends[bid] = m
        elif t == "delta":
            deltas_ok = deltas_ok and m.get("id") in starts and m.get("id") not in ends
        elif t == "tool_result":
            ref = starts.get(m.get("for"))
            refs_ok = refs_ok and ref is not None and ref.get("kind") == "tool_call"
        elif t == "job":
            jid = m.get("id")
            phase = m.get("phase")
            seen = jobs.setdefault(jid, set())
            if phase == "output":
                job_order_ok = job_order_ok and "start" in seen
            elif phase == "end":
                job_order_ok = job_order_ok and "start" in seen
            seen.add(phase)
    check(label + "-block-pairs", deltas_ok and set(starts) == set(ends),
          "starts=%d ends=%d" % (len(starts), len(ends)))
    check(label + "-tool-result-refs", refs_ok)
    check(label + "-job-order", job_order_ok)


def run_demo(core, choice):
    with tempfile.TemporaryDirectory(prefix="demo-" + choice + "-", dir=SMOKE) as td:
        ws = Path(td)
        (ws / "keep.txt").write_text("real workspace\n", encoding="utf-8")
        # 故意放坏 mcp.json：script 模式不得自动发现，更不能把外部启动失败刷进转录。
        (ws / "mcp.json").write_text(
            json.dumps({"mcpServers": {"broken": {"command": "definitely-not-a-command"}}}),
            encoding="utf-8")
        s = CoreSession(core, "demo", ws)
        try:
            hello = s.recv_until(lambda m: m.get("t") == "hello")
            require("demo-" + choice + "-hello", hello.get("protocol") == 6)
            require("demo-" + choice + "-mcp-off", "mcp" not in hello and "mcp" not in hello.get("caps", []))
            s.send({"t": "hello", "protocol": 6, "gui": "script-smoke"})
            s.send({"t": "prompt", "client_id": "p1", "text": "跑演示"})
            ask = s.recv_until(lambda m: m.get("t") == "ask")
            require("demo-" + choice + "-ask", ask.get("kind") == "permission")
            s.send({"t": "answer", "id": ask["id"], "choice": choice})
            idle = s.recv_until(lambda m: m.get("t") == "state" and m.get("value") == "idle")
            require("demo-" + choice + "-idle", idle.get("value") == "idle")
            target = ws / ".ecdi" / "script-demo.txt"
            exists = target.exists()
            require("demo-" + choice + "-real-write", exists == (choice == "allow"),
                    "exists=%s choice=%s" % (exists, choice))
            if exists:
                require("demo-" + choice + "-content", "批准写入后" in target.read_text(encoding="utf-8"))
            s.finish()
            require("demo-" + choice + "-exit", s.proc.returncode == 0, s.stderr())
            protocol_checks("demo-" + choice, s.messages)
            require("demo-" + choice + "-no-usage", not any(m.get("t") == "usage" for m in s.messages))
            text = json.dumps(s.messages, ensure_ascii=False)
            require("demo-" + choice + "-mcp-silent", "[MCP]" not in text)
        finally:
            if s.proc.poll() is None:
                kill_tree(s.proc)


def run_job(core):
    with tempfile.TemporaryDirectory(prefix="job-", dir=SMOKE) as td:
        ws = Path(td)
        (ws / "mcp.json").write_text(
            json.dumps({"mcpServers": {"broken": {"command": "definitely-not-a-command"}}}),
            encoding="utf-8")
        s = CoreSession(core, "job", ws)
        try:
            hello = s.recv_until(lambda m: m.get("t") == "hello")
            require("job-hello", "mcp" not in hello)
            s.send({"t": "hello", "protocol": 6, "gui": "script-smoke"})
            s.send({"t": "prompt", "client_id": "p1", "text": "跑后台作业"})
            ask = s.recv_until(lambda m: m.get("t") == "ask")
            require("job-ask", ask.get("kind") == "permission")
            s.send({"t": "answer", "id": ask["id"], "choice": "allow"})
            end = s.recv_until(lambda m: m.get("t") == "job" and m.get("phase") == "end")
            job_id = end.get("id")
            require("job-end-id", bool(job_id), end)
            if not any(m.get("t") == "state" and m.get("value") == "idle" for m in s.messages):
                s.recv_until(lambda m: m.get("t") == "state" and m.get("value") == "idle")
            s.finish()
            require("job-exit", s.proc.returncode == 0, s.stderr())
            protocol_checks("job", s.messages)
            phases = {m.get("phase") for m in s.messages if m.get("t") == "job" and m.get("id") == job_id}
            require("job-all-phases", phases == {"start", "output", "end"}, sorted(phases))
            calls = [m for m in s.messages if m.get("t") == "block_start" and m.get("kind") == "tool_call"]
            names = [m.get("name") for m in calls]
            require("job-call-sequence", names == ["run_command", "job_output", "job_output", "job_list"], names)
            output_args = [m.get("args", {}).get("job_id") for m in calls if m.get("name") == "job_output"]
            require("job-actual-id", output_args == [job_id, job_id], output_args)
            require("job-no-usage", not any(m.get("t") == "usage" for m in s.messages))
        finally:
            if s.proc.poll() is None:
                kill_tree(s.proc)


def startup_checks(core):
    cases = [
        ("startup-unknown-provider", ["--provider=unknown"], "未知 --provider"),
        ("startup-unknown-script", ["--provider=script", "--script=unknown"], "未知 --script"),
        ("startup-openai-required", [], "缺少必填参数"),
    ]
    for name, args, needle in cases:
        r = subprocess.run([str(core)] + args, cwd=ROOT, env=clean_env(),
                           input="", capture_output=True, text=True, encoding="utf-8",
                           errors="replace", timeout=10)
        require(name, r.returncode == 2 and needle in r.stderr, r.stderr[-300:])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--core", default=str(ROOT / "core" / "bin" / "ecdi-core.exe"))
    args = parser.parse_args()
    core = Path(args.core).resolve()
    SMOKE.mkdir(parents=True, exist_ok=True)
    RESULT.unlink(missing_ok=True)
    if not core.exists():
        check("core-present", False, str(core))
        return 2
    try:
        startup_checks(core)
        run_demo(core, "allow")
        run_demo(core, "deny")
        run_job(core)
    except Exception as exc:
        check("smoke-completed", False, repr(exc))
    summary = {"passed": len(CHECKS) - len(FAILS), "failed": len(FAILS),
               "fails": FAILS, "checks": CHECKS}
    RESULT.write_text(json.dumps(summary, ensure_ascii=False, indent=2), encoding="utf-8")
    print("RESULT: %s (%d passed, %d failed)" %
          ("PASS" if not FAILS else "FAIL", summary["passed"], summary["failed"]), flush=True)
    return 0 if not FAILS else 1


if __name__ == "__main__":
    sys.exit(main())
