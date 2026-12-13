#!/usr/bin/env python3
"""Mock of a reasoning model: streams reasoning_content SLOWLY first, then the
answer FAST. This is the case that made the old cumulative-average display
creep upward. Used to verify the sliding-window rate tracks the present speed."""
import json
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8093
REASON_TOKS = 60      # reasoning tokens
REASON_DELAY = 0.033  # ~30 tok/s while "thinking"
CONTENT_TOKS = 500    # answer tokens
CONTENT_DELAY = 0.004 # ~250 tok/s while answering


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        pass

    def do_GET(self):
        body = json.dumps({"model_path": "/models/reason.gguf", "build_info": "b-reason",
                           "total_slots": 1,
                           "default_generation_settings": {"n_ctx": 4096}}).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        self.rfile.read(length)
        if self.path != "/v1/chat/completions":
            body = b'{"error":"not found"}'
            self.send_response(404)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Transfer-Encoding", "chunked")
        self.end_headers()

        def sse(obj):
            data = b"data: " + json.dumps(obj).encode() + b"\n\n"
            self.wfile.write(b"%x\r\n" % len(data) + data + b"\r\n")
            self.wfile.flush()

        # slow reasoning phase
        for i in range(REASON_TOKS):
            sse({"choices": [{"index": 0,
                              "delta": {"reasoning_content": "r%d " % i},
                              "finish_reason": None}]})
            time.sleep(REASON_DELAY)
        # fast answer phase
        for i in range(CONTENT_TOKS):
            sse({"choices": [{"index": 0,
                              "delta": {"content": "c%d " % i},
                              "finish_reason": None}]})
            time.sleep(CONTENT_DELAY)
        sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
        self.wfile.write(b"0\r\n\r\n")
        self.wfile.flush()


if __name__ == "__main__":
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()