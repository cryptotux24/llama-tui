#!/usr/bin/env python3
"""Demo: echte CLAUDE.md/AGENTS.md-Dateien lesen lassen und zeigen, was der
Server tatsächlich in der chat-completions-Anfrage bekommt."""
import json
import os
import sys

sys.path.insert(0, os.path.abspath(os.path.join(os.path.dirname(__file__), "..")))
from framework import Server, TuiApp

DEMO_DIR = "/tmp/ctx-demo"
os.makedirs(DEMO_DIR, exist_ok=True)

with open(os.path.join(DEMO_DIR, "CLAUDE.md"), "w") as f:
    f.write("""# Project: llama-tui

## Build
- `make` builds the static binaries, `make dynamic` the dynamic ones.
- `make test` runs the full suite.

## Conventions
- Pure C++17, no external dependencies.
- Keep the threading model: UI thread owns UI state, workers talk via events.
""")

with open(os.path.join(DEMO_DIR, "AGENTS.md"), "w") as f:
    f.write("""# Agent notes
- Never commit directly to main.
- German responses are fine, code comments in English.
""")

capture = os.path.join(DEMO_DIR, "capture.jsonl")
if os.path.exists(capture):
    os.remove(capture)

with Server("context_server.py", env={"CONTEXT_CAPTURE": capture}) as url:
    cwd = os.getcwd()
    os.chdir(DEMO_DIR)
    try:
        with TuiApp("llama-tui-dynamic", url=url, cols=100, rows=30) as tui:
            tui.pump(1.0)
            print("=== Startup-Screen (Auszug) ===")
            for line in tui.screen_text().splitlines():
                if "Loaded" in line or "Connecting" in line or "Connected" in line:
                    print(line.rstrip())
            tui.send_line("hallo")
            tui.pump(1.5)
    finally:
        os.chdir(cwd)

print("\n=== System-Message, die der Server erhalten hat ===")
with open(capture) as f:
    req = json.loads(f.readline())
for m in req["messages"]:
    if m["role"] == "system":
        print(m["content"])
print("\n=== Tools in der Anfrage ===")
print([t["function"]["name"] for t in req.get("tools", [])])