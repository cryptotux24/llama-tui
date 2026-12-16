#!/usr/bin/env python3
"""Mock server for the /save code-block tests.

Simulates GET /props, GET /v1/models, GET /tools and
POST /v1/chat/completions (SSE). Every chat request is answered directly
(no tool calls) with a message that contains two fenced code blocks, so the
client can save "the last X code blocks".
"""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

REPLY = (
    "Here is an example:\n"
    "```python\n"
    "print('hello')\n"
    "```\n"
    "And one more:\n"
    "```bash\n"
    "echo hi\n"
    "```\n"
    "Done."
)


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
                "model_path": "/models/code-model.gguf",
                "build_info": "b9999-mock",
                "total_slots": 1,
                "is_sleeping": False,
                "default_generation_settings": {"n_ctx": 4096},
            })
        elif self.path == "/v1/models":
            self._json({"object": "list", "data": [{"id": "code-model", "object": "model"}]})
        elif self.path == "/tools":
            self._json([])
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        if self.path != "/v1/chat/completions":
            self._json({"error": "not found"}, 404)
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()

        def sse(obj):
            self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
            self.wfile.flush()

        # stream the reply word by word
        for word in REPLY.split(" "):
            sse({"choices": [{"index": 0, "delta": {"content": word + " "}}]})
        sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
        sse({"choices": [], "usage": {"prompt_tokens": 10, "completion_tokens": 30,
                                      "total_tokens": 40}})
        self.wfile.write(b"data: [DONE]\n\n")


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8099
    server = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    print(f"code-block mock server on http://127.0.0.1:{port}")
    server.serve_forever()