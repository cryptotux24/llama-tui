#!/usr/bin/env python3
"""Mock llama.cpp server with skills_list / skills_read tools.

- GET /tools advertises both tools.
- POST /tools:
    skills_list -> plain-text list of the server-side skills
    skills_read -> content of the requested server-side skill
- /v1/chat/completions walks a scripted sequence so a test can drive the
  whole tool loop in one turn:
    1. tool call skills_list
    2. tool call skills_read {"name": "local-one"}   (client must answer
       this locally from .claude/skills - the server must never see it)
    3. tool call skills_read {"name": "server-only"} (client must fall
       back to the server)
    4. final answer
- Every POST /tools is appended as one JSON line to the file given by the
  SKILLS_LOG env var, so tests can verify which calls reached the server.
"""
import json
import os
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8101
SKILLS_LOG = os.environ.get("SKILLS_LOG")

TOOLS = [
    {"tool": "list", "type": "mcp", "mcp_server": "skills",
     "definition": {"type": "function", "function": {
         "name": "list", "description": "List available skills.",
         "parameters": {"type": "object", "properties": {}}}}},
    {"tool": "read", "type": "mcp", "mcp_server": "skills",
     "definition": {"type": "function", "function": {
         "name": "read", "description": "Read a skill.",
         "parameters": {"type": "object", "properties": {
             "name": {"type": "string", "description": "Skill name"}},
             "required": ["name"]}}}},
]

SERVER_SKILLS = {
    "alpha": "Server skill alpha",
    "server-only": "Server-only skill",
}

chat_step = 0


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
            self._json({"model_path": "/models/skills.gguf", "build_info": "b-skills",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "skills-model"}]})
        elif self.path == "/tools":
            self._json(TOOLS)
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        global chat_step
        length = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(length) or b"{}")
        if self.path == "/tools":
            tool = body.get("tool", "?")
            params = body.get("params", {})
            if SKILLS_LOG:
                with open(SKILLS_LOG, "a") as f:
                    f.write(json.dumps({"tool": tool, "params": params}) + "\n")
            if tool in ("skills_list", "list"):
                text = "server skills:\n" + "".join(
                    "- %s: %s\n" % (name, desc)
                    for name, desc in sorted(SERVER_SKILLS.items()))
            elif tool in ("skills_read", "read"):
                name = params.get("name", "")
                if name in SERVER_SKILLS:
                    text = "SERVER CONTENT of %s" % name
                else:
                    text = "Error: unknown skill %s" % name
            else:
                text = "ok: %s" % tool
            self._json({"plain_text_response": text})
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

        step = chat_step
        chat_step += 1
        if step == 0:
            sse({"choices": [{"index": 0, "delta": {"tool_calls": [{
                "index": 0, "id": "call_list", "type": "function",
                "function": {"name": "list", "arguments": "{}"}}]},
                "finish_reason": None}]})
            sse({"choices": [{"index": 0, "delta": {},
                              "finish_reason": "tool_calls"}]})
        elif step == 1:
            sse({"choices": [{"index": 0, "delta": {"tool_calls": [{
                "index": 0, "id": "call_read_local", "type": "function",
                "function": {"name": "read",
                             "arguments": '{"name": "local-one"}'}}]},
                "finish_reason": None}]})
            sse({"choices": [{"index": 0, "delta": {},
                              "finish_reason": "tool_calls"}]})
        elif step == 2:
            sse({"choices": [{"index": 0, "delta": {"tool_calls": [{
                "index": 0, "id": "call_read_server", "type": "function",
                "function": {"name": "read",
                             "arguments": '{"name": "server-only"}'}}]},
                "finish_reason": None}]})
            sse({"choices": [{"index": 0, "delta": {},
                              "finish_reason": "tool_calls"}]})
        else:
            sse({"choices": [{"index": 0, "delta": {"content": "skills done"}}]})
            sse({"choices": [{"index": 0, "delta": {}, "finish_reason": "stop"}]})
        self.wfile.write(b"data: [DONE]\n\n")


if __name__ == "__main__":
    print("skills mock server auf http://127.0.0.1:%d" % PORT)
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()