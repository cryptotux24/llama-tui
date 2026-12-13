#!/usr/bin/env python3
"""Mock that ALWAYS answers with a tool call, so the client keeps looping
until it hits the tool-round limit. Used to verify LLAMA_TUI_MAX_TOOL_ROUNDS."""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8095

TOOLS = [{
    "tool": "tick",
    "display_name": "Tick",
    "type": "server",
    "permissions": {},
    "definition": {
        "type": "function",
        "function": {"name": "tick", "description": "Tick.",
                     "parameters": {"type": "object", "properties": {}}},
    },
}]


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
            self._json({"model_path": "/models/loop.gguf", "build_info": "b-loop",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "loop-model"}]})
        elif self.path == "/tools":
            self._json(TOOLS)
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        self.rfile.read(length)
        if self.path == "/tools":
            self._json({"plain_text_response": "tick"})
            return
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

        # always a tool call, never a final answer
        sse({"choices": [{"index": 0, "delta": {"tool_calls": [{
            "index": 0, "id": "call_loop", "type": "function",
            "function": {"name": "tick", "arguments": "{}"}}]},
            "finish_reason": None}]})
        sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}]})
        self.wfile.write(b"data: [DONE]\n\n")


if __name__ == "__main__":
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()