#!/usr/bin/env python3
"""Mock eines llama-servers zum Smoke-Testen von llama-tui.

Simuliert: GET /props, GET /v1/models, GET /tools, GET /metrics,
POST /v1/chat/completions (SSE), POST /tools.
Verhalten: Erste Anfrage -> Tool-Call (get_time); danach -> finale Antwort.
"""
import json
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

TOOLS = [
    {
        "tool": "get_time",
        "display_name": "Get time",
        "type": "server",
        "permissions": {},
        "definition": {
            "type": "function",
            "function": {
                "name": "get_time",
                "description": "Return the current server time.",
                "parameters": {"type": "object", "properties": {}},
            },
        },
    },
    {
        "tool": "echo",
        "display_name": "Echo",
        "type": "server",
        "permissions": {},
        "definition": {
            "type": "function",
            "function": {
                "name": "echo",
                "description": "Echo a text back.",
                "parameters": {
                    "type": "object",
                    "properties": {"text": {"type": "string", "description": "Text to echo"}},
                    "required": ["text"],
                },
            },
        },
    },
]

METRICS = """# HELP llamacpp:prompt_tokens_total Prompt tokens processed
# TYPE llamacpp:prompt_tokens_total counter
llamacpp:prompt_tokens_total 1234
llamacpp:prompt_seconds_total 10.5
llamacpp:prompt_tokens_seconds 117.5
llamacpp:tokens_predicted_total 567
llamacpp:tokens_predicted_seconds_total 12.3
llamacpp:predicted_tokens_seconds 46.1
llamacpp:requests_processing 0
llamacpp:requests_deferred 0
llamacpp:n_tokens_max 812
"""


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
        elif self.path == "/metrics":
            body = METRICS.encode()
            self.send_response(200)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(length) or b"{}")

        if self.path == "/tools":
            tool = body.get("tool")
            params = body.get("params", {})
            if tool == "get_time":
                self._json({"plain_text_response": time.strftime("%Y-%m-%d %H:%M:%S")})
            elif tool == "echo":
                self._json({"plain_text_response": "echo: " + str(params.get("text", ""))})
            else:
                self._json({"error": "unknown tool"}, 400)
            return

        if self.path == "/v1/chat/completions":
            messages = body.get("messages", [])
            last_role = messages[-1]["role"] if messages else ""
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Connection", "close")
            self.end_headers()

            def sse(obj):
                self.wfile.write(b"data: " + json.dumps(obj).encode() + b"\n\n")
                self.wfile.flush()

            if last_role != "tool":
                # Tool-Call-Antwort
                sse({
                    "choices": [{
                        "index": 0,
                        "delta": {"role": "assistant", "tool_calls": [{
                            "index": 0, "id": "call_mock_1", "type": "function",
                            "function": {"name": "get_time", "arguments": "{}"},
                        }]},
                        "finish_reason": None,
                    }],
                })
                sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "tool_calls"}]})
                self.wfile.write(b"data: [DONE]\n\n")
            else:
                # finale Antwort, in Tokens gestreamt
                for word in ["The ", "server ", "time ", "is ", "now."]:
                    sse({"choices": [{"index": 0, "delta": {"content": word}, "finish_reason": None}]})
                sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
                sse({
                    "choices": [],
                    "timings": {
                        "cache_n": 10, "prompt_n": 24, "prompt_ms": 200.0,
                        "prompt_per_second": 120.0, "predicted_n": 5,
                        "predicted_ms": 100.0, "predicted_per_token_ms": 20.0,
                        "predicted_per_second": 50.0,
                    },
                })
                self.wfile.write(b"data: [DONE]\n\n")
            return

        self._json({"error": "not found"}, 404)


if __name__ == "__main__":
    server = ThreadingHTTPServer(("127.0.0.1", 8099), Handler)
    print("mock llama-server auf http://127.0.0.1:8099")
    server.serve_forever()