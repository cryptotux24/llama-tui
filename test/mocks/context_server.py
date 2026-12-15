#!/usr/bin/env python3
"""Mock llama-server for the context-file tests.

Records every chat-completions request as one JSON line in the file given by
the CONTEXT_CAPTURE env var, then answers with a minimal SSE completion (no
tool calls, so a turn finishes in one round). Serves the endpoints needed to
connect: GET /props, GET /v1/models, GET /tools.
"""
import json
import os
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

CAPTURE = os.environ.get("CONTEXT_CAPTURE", "capture.jsonl")

# One tool definition so tests can verify that tools survive /clear and /run
# (they are fetched at connect time and sent with every chat request).
TOOLS = [
    {"tool": "get_time", "type": "server", "permissions": {},
     "definition": {"type": "function", "function": {
         "name": "get_time",
         "description": "Return the current server time.",
         "parameters": {"type": "object", "properties": {}}}}},
]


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
            self._json(TOOLS)
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(length) or b"{}")

        if self.path == "/v1/chat/completions":
            with open(CAPTURE, "a", encoding="utf-8") as f:
                f.write(json.dumps(body) + "\n")
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Connection", "close")
            self.end_headers()

            def sse(obj):
                self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
                self.wfile.flush()

            sse({"choices": [{"index": 0, "delta": {"role": "assistant", "content": "ok"},
                              "finish_reason": None}]})
            sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
            sse({"choices": [], "usage": {"prompt_tokens": 10, "completion_tokens": 1,
                                          "total_tokens": 11}})
            self.wfile.write(b"data: [DONE]\n\n")
            return

        self._json({"error": "not found"}, 404)


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8099
    server = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    server.serve_forever()