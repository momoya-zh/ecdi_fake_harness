#!/usr/bin/env python
# Thread-safe mock OpenAI-compatible SSE server for deterministic calibration.
import json
import threading
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


class MockLLMServer:
    def __init__(self, responder):
        self._responder = responder
        self._lock = threading.Lock()
        self.request_count = 0
        self.requests = []
        self._httpd = None
        self._thread = None
        self.port = None

    @property
    def base_url(self):
        return f"http://127.0.0.1:{self.port}"

    def start(self):
        outer = self

        class Handler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, *args):
                pass

            def do_POST(self):
                length = int(self.headers.get("Content-Length", "0"))
                raw = self.rfile.read(length).decode("utf-8", "replace")
                body = json.loads(raw) if raw else {}

                with outer._lock:
                    outer.request_count += 1
                    outer.requests.append({
                        "path": self.path,
                        "model": body.get("model"),
                        "message_count": len(body.get("messages") or []),
                        "tool_count": len(body.get("tools") or []),
                    })

                resp = outer._responder(body) or {}
                content = resp.get("content")
                tool_calls = resp.get("tool_calls") or []
                if "usage" in resp:
                    usage = resp["usage"]
                else:
                    usage = {"prompt_tokens": 120, "completion_tokens": 30}

                self.send_response(200)
                self.send_header("Content-Type", "text/event-stream")
                self.send_header("Cache-Control", "no-cache")
                self.send_header("Connection", "close")
                self.end_headers()

                chunks = []
                if content:
                    chunks.append("data: " + json.dumps({
                        "choices": [{"index": 0, "delta": {"role": "assistant", "content": content}}]
                    }, ensure_ascii=False) + "\n\n")

                if tool_calls:
                    tc_deltas = []
                    for idx, tc in enumerate(tool_calls):
                        args = tc.get("arguments", {})
                        args_str = args if isinstance(args, str) else json.dumps(args, ensure_ascii=False)
                        tc_deltas.append({
                            "index": idx,
                            "id": tc.get("id", f"call_mock_{idx}"),
                            "type": "function",
                            "function": {
                                "name": tc["name"],
                                "arguments": args_str,
                            },
                        })
                    payload = {"choices": [{"index": 0, "delta": {"tool_calls": tc_deltas}}]}
                    if usage is not None:
                        payload["usage"] = usage
                    chunks.append("data: " + json.dumps(payload, ensure_ascii=False) + "\n\n")
                else:
                    finish_payload = {
                        "choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]
                    }
                    if usage is not None:
                        finish_payload["usage"] = usage
                    chunks.append("data: " + json.dumps(finish_payload, ensure_ascii=False) + "\n\n")

                chunks.append("data: [DONE]\n\n")
                self.wfile.write("".join(chunks).encode("utf-8"))
                self.wfile.flush()
                self.close_connection = True

        self._httpd = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self._httpd.daemon_threads = True
        self.port = self._httpd.server_address[1]
        self._thread = threading.Thread(target=self._httpd.serve_forever, daemon=True)
        self._thread.start()
        return self

    def stop(self):
        if self._httpd is not None:
            self._httpd.shutdown()
            self._httpd.server_close()
            self._httpd = None
        if self._thread is not None:
            self._thread.join(timeout=2)
            self._thread = None

    def __enter__(self):
        return self.start()

    def __exit__(self, exc_type, exc, tb):
        self.stop()
