#!/usr/bin/env python3
"""Mock llama-server for testing the /run prompt queue.

Simulates GET /props, GET /v1/models, GET /tools,
POST /v1/chat/completions (SSE, simple answer after a short delay),
GET /requests (log of received chat requests) and GET /reset (clears the
log).

Every chat request is logged with its message count and the last user
message, so tests can verify that each queued prompt ran in a fresh
context (exactly one message per request).
"""
import json
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

DELAY = 1.2  # seconds per completion - long enough to queue prompts while busy

lock = threading.Lock()
requests_log = []


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def _json(self, obj, status=200):
        body = json.dumps(obj).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path == "/props":
            self._json({
                "model_path": "/models/mock-model-Q4_K_M.gguf",
                "build_info": "b9999-mock",
                "total_slots": 1,
                "is_sleeping": False,
                "default_generation_settings": {"n_ctx": 4096},
            })
        elif self.path == "/v1/models":
            self._json({"object": "list", "data": [{"id": "mock-model", "object": "model"}]})
        elif self.path == "/tools":
            self._json([])
        elif self.path == "/requests":
            with lock:
                self._json(requests_log)
        elif self.path == "/reset":
            with lock:
                requests_log.clear()
            self._json({"ok": True})
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(length) or b"{}")

        if self.path != "/v1/chat/completions":
            self._json({"error": "not found"}, 404)
            return

        messages = body.get("messages", [])
        last_user = ""
        for m in messages:
            if m.get("role") == "user" and isinstance(m.get("content"), str):
                last_user = m["content"]
        with lock:
            requests_log.append({"n_messages": len(messages), "last_user": last_user})

        time.sleep(DELAY)

        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()

        def sse(obj):
            self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
            self.wfile.flush()

        try:
            for word in ["reply ", "to ", last_user + "."]:
                sse({"choices": [{"index": 0, "delta": {"content": word},
                                  "finish_reason": None}]})
            sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
            sse({"choices": [], "usage": {"prompt_tokens": 8,
                                          "completion_tokens": 6,
                                          "total_tokens": 14}})
            self.wfile.write(b"data: [DONE]\n\n")
        except (BrokenPipeError, ConnectionResetError):
            pass  # the client aborted (CTRL+C / /clear) - the request is logged


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8090
    server = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(f"queue mock llama-server on http://127.0.0.1:{port}")
    server.serve_forever()