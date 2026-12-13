#!/usr/bin/env python3
"""Mock that forces the client's context-trimming: small n_ctx, high prompt_n,
long responses. Used to verify trim_history_if_needed() keeps the history
well-formed on long agentic sessions."""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8096
N_CTX = 100
PROMPT_N = 95          # > 80% of n_ctx -> triggers the trim check
REPLY = "x" * 300      # long enough that the char budget forces a cut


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
            self._json({"model_path": "/models/trim.gguf", "build_info": "b-trim",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": N_CTX}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "trim-model"}]})
        elif self.path == "/tools":
            self._json([])
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        self.rfile.read(length)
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

        # stream the long reply in a few chunks
        for i in range(0, len(REPLY), 60):
            sse({"choices": [{"index": 0, "delta": {"content": REPLY[i:i + 60]},
                              "finish_reason": None}]})
        sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
        sse({"choices": [], "timings": {
            "prompt_n": PROMPT_N, "cache_n": 0, "prompt_ms": 100.0,
            "prompt_per_second": 100.0, "predicted_n": len(REPLY),
            "predicted_ms": 1000.0, "predicted_per_token_ms": 1.0,
            "predicted_per_second": 100.0}})
        self.wfile.write(b"data: [DONE]\n\n")


if __name__ == "__main__":
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()