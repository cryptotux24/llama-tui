#!/usr/bin/env python3
"""Regression test: MCP servers must be listed even when the server's
GET /tools has NO "mcp_server" field (older llama.cpp builds). Such tools
are only marked "type": "mcp" and named "<server>_<tool>"; llama-tui must
derive the server from the name prefix instead of dumping everything into
"built-in". Also checks that /tools <server> <tool> accepts the bare tool
name behind the prefix (e.g. "goto" for "lightpanda_goto").
"""
import os
import pty
import sys
import time
import fcntl
import struct
import termios
import select

PORT = "8100"

pid, fd = pty.fork()
if pid == 0:
    os.environ["LLAMA_TUI_URL"] = "http://127.0.0.1:%s" % PORT
    os.environ["TERM"] = "xterm-256color"
    os.execv("./llama-tui-dynamic", ["./llama-tui-dynamic"])
fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 40, 100, 0, 0))

out = []
def pump(d):
    end = time.time() + d
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.02)
        if r:
            try:
                data = os.read(fd, 1 << 20)
                if not data:
                    return
                out.append(data.decode("utf-8", "replace"))
            except OSError:
                return

pump(1.0)
os.write(fd, b"/tools\n")            # -> built-in + MCP servers derived from names
pump(1.2)
top_out = list(out)
os.write(fd, b"/tools lightpanda\n")  # -> tools of the derived "lightpanda" server
pump(1.2)
os.write(fd, b"/tools lightpanda search\n")  # bare name, no params -> runs at once
pump(1.2)
os.write(fd, b"/tools lightpanda goto\n")  # bare name behind the prefix
pump(1.2)
os.write(fd, b"http://example.com\n")      # value for the required url param
pump(1.2)
os.write(fd, b"/tools lightpanda lightpanda_search\n")  # full ID still works
pump(1.2)
os.write(fd, b"/quit\n")
pump(0.5)
try:
    os.waitpid(pid, os.WNOHANG)
except ChildProcessError:
    pass
os.close(fd)

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tui_screen import screen_lines

text = "".join(out)
clean = "\n".join(screen_lines(text, 40, 100))
top_clean = "\n".join(screen_lines("".join(top_out), 40, 100))

checks = {
    "servers derived from names": "MCP servers (4):" in top_clean,
    "ccc listed": "ccc (1 tool)" in top_clean,
    "skills listed": "skills (1 tool)" in top_clean,
    "llms listed": "llms (1 tool)" in top_clean,
    "lightpanda listed": "lightpanda (2 tools)" in top_clean,
    "built-in listed separately": "built-in (2 tools):" in top_clean,
    "built-in before MCP servers":
        top_clean.find("built-in") < top_clean.find("MCP servers"),
    "mcp tools not in built-in": "ccc_search_talks [server]" not in top_clean,
    "drill-down lists server tools": "lightpanda_goto [mcp]" in clean,
    # the bare name "goto" resolves to lightpanda_goto; the call line always
    # shows the full tool ID that is POSTed
    "bare tool name accepted": "Tool call: lightpanda.lightpanda_goto" in clean,
    "param prompt shown": "Call tool lightpanda.lightpanda_goto" in clean,
    "param value used": 'url = "http://example.com"' in clean,
    "full tool ID accepted": "Tool call: lightpanda.lightpanda_search" in clean,
    "results shown": "ok: lightpanda_search" in clean and "ok: lightpanda_goto" in clean,
}

ok = True
for name, passed in checks.items():
    print(("PASS " if passed else "FAIL ") + name)
    ok = ok and passed
sys.exit(0 if ok else 1)