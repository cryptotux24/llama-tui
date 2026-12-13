#!/usr/bin/env python3
"""Mock server for testing direct MCP tool calls via /tools <server> <tool>.

Serves two MCP servers ("lightpanda" with 2 tools, "other" with 1 tool).
POST /tools answers with "ok: <tool> <params-json>" so the test can verify
which parameters the client collected and sent.
"""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8091

TOOLS = [
    {"tool": "lightpanda_goto", "type": "mcp", "mcp_server": "lightpanda",
     "definition": {"type": "function", "function": {
         "name": "lightpanda_goto",
         "description": "Navigate the current page to a URL.",
         "parameters": {
             "type": "object",
             "properties": {
                 "url": {"type": "string", "description": "The URL to open"},
                 "wait": {"type": "boolean", "description": "Wait for load"},
             },
             "required": ["url"]}}}},
    {"tool": "get_time", "type": "mcp", "mcp_server": "lightpanda",
     "definition": {"type": "function", "function": {
         "name": "get_time", "description": "Return the current server time.",
         "parameters": {"type": "object", "properties": {}}}}},
    {"tool": "search", "type": "mcp", "mcp_server": "other",
     "definition": {"type": "function", "function": {
         "name": "search", "description": "Search the web.",
         "parameters": {"type": "object",
                        "properties": {"query": {"type": "string"}},
                        "required": ["query"]}}}},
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
            self._json({"model_path": "/models/toolcall.gguf", "build_info": "b-tc",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "toolcall-model"}]})
        elif self.path == "/tools":
            self._json(TOOLS)
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(length) or b"{}")
        if self.path == "/tools":
            tool = body.get("tool", "?")
            params = body.get("params", {})
            self._json({"plain_text_response":
                        "ok: %s %s" % (tool, json.dumps(params, sort_keys=True))})
            return
        self._json({"error": "not found"}, 404)


if __name__ == "__main__":
    print("toolcall mock server auf http://127.0.0.1:%d" % PORT)
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()