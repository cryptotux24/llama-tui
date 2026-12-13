#!/usr/bin/env python3
"""Capture one TUI frame from a PTY run and convert it to HTML.

Usage: capture_frame.py <port> <outfile.html> [run_seconds]
Starts its own mock server, runs the TUI, grabs the last full frame,
converts ANSI SGR colors to HTML spans.
"""
import os
import pty
import re
import select
import socket
import subprocess
import sys
import time
import html

# Project root (two levels up from test/tools/), so the relative paths below
# work regardless of the current working directory.
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
os.chdir(ROOT)

port = sys.argv[1]
outfile = sys.argv[2]
run_seconds = float(sys.argv[3]) if len(sys.argv) > 3 else 4.0

s = socket.socket()
s.bind(("127.0.0.1", 0))
port = str(s.getsockname()[1])
s.close()

mock = subprocess.Popen([sys.executable, "test/mocks/stats_mock_server.py", port],
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(0.5)

pid, fd = pty.fork()
if pid == 0:
    os.environ["TERM"] = "xterm-256color"
    os.execv("./llama-stats", ["llama-stats", f"http://127.0.0.1:{port}"])

buf = b""
deadline = time.time() + run_seconds
while time.time() < deadline:
    r, _, _ = select.select([fd], [], [], 0.2)
    if r:
        try:
            chunk = os.read(fd, 65536)
        except OSError:
            break
        if not chunk:
            break
        buf += chunk

os.write(fd, b"q")
time.sleep(0.3)
try:
    os.read(fd, 65536)
except OSError:
    pass
os.waitpid(pid, 0)
mock.terminate()

text = buf.decode("utf-8", "replace")
# Last frame = everything after the final clear-screen.
frame = text.split("\x1b[2J")[-1]
frame = frame.replace("\x1b[H", "").replace("\x1b[?25h", "").replace("\x1b[?1049l", "")

# Convert ANSI SGR to HTML.
SGR = {
    "0": "", "1": "font-weight:bold", "2": "color:#767676",
    "31;1": "color:#e06c75;font-weight:bold",
    "32;1": "color:#98c379;font-weight:bold",
    "33;1": "color:#e5c07b;font-weight:bold",
    "36;1": "color:#56b6c2;font-weight:bold",
    "36": "color:#56b6c2",
}

out_lines = []
for line in frame.split("\n"):
    parts = []
    pos = 0
    open_style = None
    for m in re.finditer(r"\x1b\[([0-9;]*)m", line):
        plain = line[pos:m.start()]
        if plain:
            parts.append(f'<span style="{open_style}">' + html.escape(plain) + "</span>"
                         if open_style else html.escape(plain))
        code = m.group(1)
        if open_style:
            parts.append("</span>")
        open_style = SGR.get(code, "") if code else None
        if code == "0":
            open_style = None
        pos = m.end()
    rest = line[pos:]
    if rest:
        parts.append(f'<span style="{open_style}">' + html.escape(rest) + "</span>"
                     if open_style else html.escape(rest))
    if open_style:
        parts.append("</span>")
    out_lines.append("".join(parts) if "".join(parts) else "&nbsp;")

html_doc = f"""<!doctype html>
<meta charset="utf-8">
<style>
  body {{ background:#1e2127; margin:0; padding:24px; }}
  pre {{ font-family:'DejaVu Sans Mono',monospace; font-size:15px;
         line-height:1.35; color:#abb2bf; margin:0; }}
</style>
<pre>{chr(10).join(out_lines)}</pre>
"""
with open(outfile, "w") as f:
    f.write(html_doc)
print(f"wrote {outfile}")