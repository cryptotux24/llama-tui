#!/usr/bin/env python3
"""Stress mock: streams many tokens fast, to measure llama-tui render speed."""
import json
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8098
NTOK = int(sys.argv[2]) if len(sys.argv) > 2 else 1500
DELAY_MS = float(sys.argv[3]) if len(sys.argv) > 3 else 0.0  # per-token delay


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, fmt, *args):
        pass

    def do_GET(self):
        body = json.dumps({"model_path": "/models/stress.gguf", "build_info": "b-stress",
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

        def sse_chunk(obj):
            data = b"data: " + json.dumps(obj).encode() + b"\n\n"
            self.wfile.write(b"%x\r\n" % len(data) + data + b"\r\n")
            self.wfile.flush()

        t0 = time.time()
        for i in range(NTOK):
            sse_chunk({"choices": [{"index": 0,
                                    "delta": {"content": "tok%d " % i},
                                    "finish_reason": None}]})
            if DELAY_MS:
                time.sleep(DELAY_MS / 1000.0)
        sse_chunk({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
        sse_chunk({"choices": [], "timings": {
            "prompt_n": 10, "cache_n": 0, "prompt_ms": 100.0, "prompt_per_second": 100.0,
            "predicted_n": NTOK, "predicted_ms": 1000.0,
            "predicted_per_token_ms": 1000.0 / NTOK, "predicted_per_second": NTOK}})
        self.wfile.write(b"0\r\n\r\n")
        self.wfile.flush()
        elapsed = time.time() - t0
        sys.stderr.write("server streamed %d tokens in %.2fs (%.0f tok/s)\n"
                         % (NTOK, elapsed, NTOK / max(elapsed, 1e-9)))
        sys.stderr.flush()


if __name__ == "__main__":
    server = ThreadingHTTPServer(("127.0.0.1", PORT), Handler)
    server.serve_forever()