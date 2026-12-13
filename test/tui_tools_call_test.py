#!/usr/bin/env python3
"""Test for the reworked /tools command and direct MCP tool calls.

/tools                  -> lists the MCP servers with their tool counts
/tools <server>         -> lists all tools of that MCP server
/tools <server> <tool>  -> calls the tool directly: the client asks for one
                           value per parameter (required params must be
                           filled, empty skips optional ones), then executes
                           via POST /tools. CTRL+C cancels the collection.
"""
import os
import pty
import sys
import time
import fcntl
import struct
import termios
import select

PORT = "8091"
URL = "http://127.0.0.1:%s" % PORT

pid, fd = pty.fork()
if pid == 0:
    os.environ["LLAMA_TUI_URL"] = URL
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

# --- level 1: MCP servers with tool counts
os.write(fd, b"/tools\n")
pump(1.0)

# --- level 2: tools of one MCP server
os.write(fd, b"/tools lightpanda\n")
pump(1.0)

# --- level 3a: tool without parameters runs immediately
os.write(fd, b"/tools lightpanda get_time\n")
pump(1.0)

# --- level 3b: tool with parameters asks for the values
os.write(fd, b"/tools lightpanda lightpanda_goto\n")
pump(1.0)
os.write(fd, b"\n")            # empty value for a required param -> re-prompt
pump(0.6)
os.write(fd, b"http://example.com\n")
pump(0.6)
os.write(fd, b"\n")            # empty value for an optional param -> skipped
pump(1.0)

# --- level 3c: unknown tool
os.write(fd, b"/tools lightpanda nope\n")
pump(1.0)

# --- cancel with CTRL+C while collecting values
os.write(fd, b"/tools other search\n")
pump(1.0)
os.write(fd, b"\x03")
pump(0.6)

os.write(fd, b"/quit\n")
pump(0.5)
try:
    os.waitpid(pid, os.WNOHANG)
except ChildProcessError:
    pass
os.close(fd)

text = "".join(out)

checks = {
    "level 1: server list header": "MCP servers (2):" in text,
    "level 1: lightpanda with count": "lightpanda (2 tools)" in text,
    "level 1: other with count": "other (1 tool)" in text,
    "level 2: tools of lightpanda": "lightpanda_goto [mcp]" in text,
    "level 3a: immediate call announced": "Tool call: lightpanda.get_time {}" in text,
    "level 3a: result shown": "ok: get_time {}" in text,
    "level 3b: prompt header": "Call tool lightpanda.lightpanda_goto" in text,
    "level 3b: required param asked": "url (string, required): The URL to open" in text,
    "level 3b: empty required re-prompted": "url is required" in text,
    "level 3b: value echoed": 'url = "http://example.com"' in text,
    "level 3b: optional param asked": "wait (boolean, optional)" in text,
    "level 3b: empty optional skipped": "wait = (skipped)" in text,
    "level 3b: call executed with params":
        'Tool call: lightpanda.lightpanda_goto {"url":"http://example.com"}' in text,
    "level 3b: result shown": "ok: lightpanda_goto" in text,
    "level 3c: unknown tool rejected": "Unknown tool: lightpanda.nope" in text,
    "cancel: CTRL+C cancels collection": "Tool call cancelled." in text,
}

ok = True
for name, passed in checks.items():
    print(("PASS " if passed else "FAIL ") + name)
    ok = ok and passed
sys.exit(0 if ok else 1)