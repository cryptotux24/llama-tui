#!/usr/bin/env python3
"""Mock with long tool descriptions, to verify /tools formatting (max 2 lines,
ellipsised, hanging indent)."""
import json
import sys
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT = int(sys.argv[1]) if len(sys.argv) > 1 else 8092

LONG_DESC = ("Dismiss the cookie consent banner on the current page: the browser "
             "offers the banner's own controls to a decision model (Gemini Decisions "
             "or TypeSafe System One), clicks the one it picks, and re-reads the page "
             "to check the banner went. Returns JSON - `dismissed` is what was clicked, "
             "`verified` whether the page agreed afterwards, `selectors` the controls "
             "clicked in order, and `reason` why nothing happened when nothing did. "
             "A click that leaves a banner up (a confirmation, say) is followed by one "
             "more pick. A page with nothing to click costs no model call; passing "
             "`selectors` clicks them in order and asks nothing, which is how a "
             "recorded call replays. Otherwise needs TYPESAFE_API_KEY, or "
             "GOOGLE_API_KEY/GEMINI_API_KEY with LIGHTPANDA_DECISION_PROVIDER=gemini.")

TOOLS = [
    {"tool": "get_time", "type": "server",
     "definition": {"type": "function", "function": {
         "name": "get_time", "description": "Return the current server time.",
         "parameters": {"type": "object", "properties": {}}}}},
    {"tool": "lightpanda_acceptCookies", "type": "mcp", "mcp_server": "lightpanda",
     "definition": {"type": "function", "function": {
         "name": "lightpanda_acceptCookies", "description": LONG_DESC,
         "parameters": {"type": "object", "properties": {}}}}},
    {"tool": "lightpanda_goto", "type": "mcp", "mcp_server": "lightpanda",
     "definition": {"type": "function", "function": {
         "name": "lightpanda_goto",
         "description": "Navigate the current page to a URL. Returns the HTTP status "
                        "once waitUntil fires, or a timeout notice; a 4xx or 5xx means "
                        "the page you got is an error page, not the content.",
         "parameters": {"type": "object", "properties": {}}}}},
    {"tool": "no_desc", "type": "server",
     "definition": {"type": "function", "function": {"name": "no_desc",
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
            self._json({"model_path": "/models/longdesc.gguf", "build_info": "b-ld",
                        "total_slots": 1,
                        "default_generation_settings": {"n_ctx": 4096}})
        elif self.path == "/v1/models":
            self._json({"data": [{"id": "longdesc-model"}]})
        elif self.path == "/tools":
            self._json(TOOLS)
        else:
            self._json({"error": "not found"}, 404)

    def do_POST(self):
        self._json({"error": "not found"}, 404)


if __name__ == "__main__":
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()