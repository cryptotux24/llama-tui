#!/usr/bin/env python3
"""Mock of an OLDER llama.cpp build's GET /tools: MCP tools carry no
"mcp_server" field - they are only marked "type": "mcp" and named
"<server>_<tool>". llama-tui must still group them into their MCP servers
(derived from the name prefix) instead of dumping them into "built-in".
"""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8100

TOOLS = [
    # built-in server tools (no type "mcp", no mcp_server)
    {"tool": "read_file", "type": "server",
     "definition": {"type": "function", "function": {
         "name": "read_file", "description": "Read the contents of a file.",
         "parameters": {"type": "object", "properties": {
             "path": {"type": "string", "description": "Path to the file"}}}}}},
    {"tool": "exec_shell_command", "type": "server",
     "definition": {"type": "function", "function": {
         "name": "exec_shell_command", "description": "Execute a shell command.",
         "parameters": {"type": "object", "properties": {}}}}},
    # MCP tools WITHOUT the mcp_server field (old llama.cpp format)
    {"tool": "ccc_search_talks", "type": "mcp",
     "definition": {"type": "function", "function": {
         "name": "ccc_search_talks", "description": "Search media.ccc.de.",
         "parameters": {"type": "object", "properties": {
             "query": {"type": "string", "description": "Query"}}}}}},
    {"tool": "skills_list", "type": "mcp",
     "definition": {"type": "function", "function": {
         "name": "skills_list", "description": "List available skills.",
         "parameters": {"type": "object", "properties": {}}}}},
    {"tool": "llms_start_task", "type": "mcp",
     "definition": {"type": "function", "function": {
         "name": "llms_start_task", "description": "Start a background task.",
         "parameters": {"type": "object", "properties": {}}}}},
    {"tool": "lightpanda_goto", "type": "mcp",
     "definition": {"type": "function", "function": {
         "name": "lightpanda_goto", "description": "Navigate to a URL.",
         "parameters": {"type": "object", "properties": {
             "url": {"type": "string", "description": "The URL to open"}}}}}},
    {"tool": "lightpanda_search", "type": "mcp",
     "definition": {"type": "function", "function": {
         "name": "lightpanda_search", "description": "Run a web search.",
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
            self._json({"model_path": "/models/legacy.gguf", "build_info": "b-legacy",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "legacy-model"}]})
        elif self.path == "/tools":
            self._json(TOOLS)
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        length = int(self.headers.get("Content-Length", 0))
        body = json.loads(self.rfile.read(length) or b"{}")
        if self.path == "/tools":
            tool = body.get("tool")
            self._json({"plain_text_response": "ok: " + str(tool)})
        else:
            self._json({"error": "not found"}, 404)


if __name__ == "__main__":
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()