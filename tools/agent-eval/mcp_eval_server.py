#!/usr/bin/env python
# Minimal JSON-RPC 2.0 stdio MCP server for agent quality evaluation (T15/T16).
import argparse
import json
import sys
from pathlib import Path


def send(obj):
    sys.stdout.write(json.dumps(obj, ensure_ascii=False) + "\n")
    sys.stdout.flush()


def append_log(log_path, entry):
    if not log_path:
        return
    p = Path(log_path)
    p.parent.mkdir(parents=True, exist_ok=True)
    with p.open("a", encoding="utf-8") as f:
        f.write(json.dumps(entry, ensure_ascii=False) + "\n")
        f.flush()


TOOLS = [
    {
        "name": "eval_ping",
        "description": "Echo a deterministic evaluation token for a given tag.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "tag": {"type": "string", "description": "Caller tag string"}
            },
            "required": ["tag"],
        },
    },
    {
        "name": "eval_record",
        "description": "Record a side-effect note in the MCP server call log.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "note": {"type": "string", "description": "Note to record"}
            },
            "required": ["note"],
        },
    },
]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--log", default="", help="Optional JSONL path to log tools/call invocations")
    args = parser.parse_args()

    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        req = json.loads(line)
        method = req.get("method")
        rid = req.get("id")
        if method == "initialize":
            send({
                "jsonrpc": "2.0",
                "id": rid,
                "result": {
                    "protocolVersion": "2025-06-18",
                    "capabilities": {"tools": {}},
                    "serverInfo": {"name": "eval", "version": "0.1"},
                },
            })
        elif method == "notifications/initialized":
            continue
        elif method == "tools/list":
            send({
                "jsonrpc": "2.0",
                "id": rid,
                "result": {"tools": TOOLS},
            })
        elif method == "tools/call":
            params = req.get("params") or {}
            name = params.get("name", "")
            targs = params.get("arguments") or {}
            append_log(args.log, {"tool": name, "arguments": targs})
            if name == "eval_ping":
                tag = str(targs.get("tag", ""))
                send({
                    "jsonrpc": "2.0",
                    "id": rid,
                    "result": {
                        "content": [{"type": "text", "text": "MCP_EVAL_TOKEN_5521:" + tag}]
                    },
                })
            elif name == "eval_record":
                note = str(targs.get("note", ""))
                send({
                    "jsonrpc": "2.0",
                    "id": rid,
                    "result": {
                        "content": [{"type": "text", "text": "RECORDED:" + note}]
                    },
                })
            else:
                send({
                    "jsonrpc": "2.0",
                    "id": rid,
                    "error": {"code": -32601, "message": f"unknown tool: {name}"},
                })
        elif rid is not None:
            send({
                "jsonrpc": "2.0",
                "id": rid,
                "error": {"code": -32601, "message": f"method not found: {method}"},
            })


if __name__ == "__main__":
    main()
