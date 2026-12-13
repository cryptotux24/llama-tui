#!/usr/bin/env python3
"""Tests the /set command: runtime overrides of the LLAMA_TUI_* settings.

Phase 1 (mock server, :8099): the settings UI - confirmation messages, the
listing, prefix/case tolerance and the validation errors.
Phase 2 (toolloop server, :8095): a setting actually taking effect - the
server always answers with a tool call, so after /set MAX_TOOL_ROUNDS=2 the
turn must stop with "Tool round limit (2) reached".
"""
import os
import pty
import sys
import time
import fcntl
import struct
import termios
import select

results = []
def check(name, passed):
    results.append((name, passed))
    print(("PASS " if passed else "FAIL ") + name)

def spawn(port):
    pid, fd = pty.fork()
    if pid == 0:
        os.environ["LLAMA_TUI_URL"] = "http://127.0.0.1:%s" % port
        os.environ["TERM"] = "xterm-256color"
        os.execv("./llama-tui-dynamic", ["./llama-tui-dynamic"])
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))
    return pid, fd

def make_pumper(fd, out):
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
    return pump

# ------------------------------------------------------- phase 1: settings UI
pid, fd = spawn(8099)
out = []
pump = make_pumper(fd, out)

def send(cmd):
    os.write(fd, (cmd + "\n").encode())
    pump(0.6)

pump(1.0)  # startup + connect
send("/set MAX_TOOL_ROUNDS=123")        # -> confirmation
send("/set")                            # -> settings listing (shows 123)
send("/set LLAMA_TUI_HTTP_TIMEOUT=30")  # -> prefix stripped
send("/set scrollback=0")               # -> case-insensitive, 0 = unlimited
send("/set FOO=1")                      # -> unknown setting
send("/set MAX_TOOL_ROUNDS=abc")        # -> invalid value
send("/set MAX_TOOL_ROUNDS")            # -> usage (no '=')
os.write(fd, b"/quit\n")  # Ctrl+C only aborts now; /quit exits
pump(0.5)
try:
    os.waitpid(pid, os.WNOHANG)
except ChildProcessError:
    pass
os.close(fd)

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tui_screen import screen_lines

clean = "\n".join(screen_lines("".join(out), 30, 100))
check("confirmation shown", "MAX_TOOL_ROUNDS = 123" in clean)
check("settings listing shown", "Settings (change with /set NAME=value):" in clean)
check("listing reflects new value", "MAX_TOOL_ROUNDS = 123" in clean)
check("LLAMA_TUI_ prefix stripped", "HTTP_TIMEOUT = 30" in clean)
check("case-insensitive + unlimited", "SCROLLBACK = 0 (unlimited)" in clean)
check("unknown setting rejected", "Unknown setting: FOO" in clean)
check("invalid value rejected", "Invalid value for MAX_TOOL_ROUNDS" in clean)
check("usage without '=' shown", "Usage: /set NAME=value" in clean)

# --------------------------------------- phase 2: the value takes effect
pid2, fd2 = spawn(8095)
out2 = []
pump2 = make_pumper(fd2, out2)

pump2(1.0)                                   # connect to the toolloop server
os.write(fd2, b"/set MAX_TOOL_ROUNDS=2\n")   # override at runtime
pump2(0.5)
os.write(fd2, b"loop\n")                     # server always answers w/ a tool call
pump2(4.0)                                   # let it hit the (new) limit
txt2 = "".join(out2)
check("set MAX_TOOL_ROUNDS takes effect", "Tool round limit (2) reached" in txt2)

os.write(fd2, b"/quit\n")  # Ctrl+C only aborts now; /quit exits
pump2(0.5)
try:
    os.waitpid(pid2, os.WNOHANG)
except ChildProcessError:
    pass
os.close(fd2)

failed = [n for n, ok in results if not ok]
print("\n%d/%d checks passed" % (len(results) - len(failed), len(results)))
sys.exit(1 if failed else 0)