#!/usr/bin/env python3
"""Regression test for the /tools drill-down and its formatting.

/tools            lists the built-in tools first (the tools llama-server
                  offers without an MCP server), then the MCP servers with
                  their tool counts.
/tools <server>   lists the tools of that MCP server.

Formatting of the tool entries: long descriptions must be cut to at most 2
lines and ellipsised, short ones shown in full, and tools without a
description must not show a dangling " - ".
"""
import os
import pty
import sys
import time
import fcntl
import struct
import termios
import select

PORT = "8092"
TAIL_PHRASE = "Otherwise needs TYPESAFE_API_KEY"  # end of the long description

pid, fd = pty.fork()
if pid == 0:
    os.environ["LLAMA_TUI_URL"] = "http://127.0.0.1:%s" % PORT
    os.environ["TERM"] = "xterm-256color"
    os.execv("./llama-tui-dynamic", ["./llama-tui-dynamic"])
fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))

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
os.write(fd, b"/tools\n")             # -> built-in tools, then MCP servers
pump(1.2)
top_out = list(out)                   # snapshot of the top-level listing
os.write(fd, b"/tools lightpanda\n")  # -> the MCP server's tools
pump(1.2)
os.write(fd, b"/tools built-in\n")    # -> the built-in tools
pump(1.2)
os.write(fd, b"/quit\n")  # Ctrl+C only aborts now; /quit exits
pump(0.5)
try:
    os.waitpid(pid, os.WNOHANG)
except ChildProcessError:
    pass
os.close(fd)

import re
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tui_screen import screen_lines

# Reconstruct the final screen from the output stream: works regardless of
# whether the TUI redraws the whole screen every frame or only changed rows.
text = "".join(out)
clean = "\n".join(screen_lines(text, 30, 100))
top_clean = "\n".join(screen_lines("".join(top_out), 30, 100))

checks = {
    "server list header": "MCP servers (1):" in clean,
    "mcp server listed with count": "lightpanda (2 tools)" in clean,
    "built-in tools listed with count": "built-in (2 tools)" in clean,
    # Top-level listing: built-in tools first, then the MCP servers.
    "top level: built-in header": "built-in (2 tools):" in top_clean,
    "top level: built-in tools listed by name":
        "get_time [server]" in top_clean and "no_desc [server]" in top_clean,
    "top level: built-in before MCP servers":
        top_clean.find("built-in") < top_clean.find("MCP servers"),
    "top level: mcp server listed with count": "lightpanda (2 tools)" in top_clean,
    "mcp tools listed after drill-down": "lightpanda_goto [mcp]" in clean,
    "short description shown in full": "Return the current server time." in clean,
    "long description ellipsised": "\u2026" in clean,
    "long description tail cut off": TAIL_PHRASE not in clean,
    "tool without description has no dangling dash":
        re.search(r"no_desc \[server\]\s*$", clean, re.M) is not None,
}

ok = True
for name, passed in checks.items():
    print(("PASS " if passed else "FAIL ") + name)
    ok = ok and passed
sys.exit(0 if ok else 1)