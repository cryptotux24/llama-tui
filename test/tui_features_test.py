#!/usr/bin/env python3
"""Tests the new features: /connect <url>, activity spinner, live perf stats,
engine perf stats, and the scrollback buffer."""
import os
import pty
import sys
import time
import fcntl
import struct
import termios
import select

cols, rows = 100, 30
MOCK = "http://127.0.0.1:8099"
STRESS = "http://127.0.0.1:8098"

pid, fd = pty.fork()
if pid == 0:
    os.environ["LLAMA_TUI_URL"] = MOCK
    os.environ["TERM"] = "xterm-256color"
    os.execv("./llama-tui-dynamic", ["./llama-tui-dynamic"])
fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

out = []
all_out = []  # full stream since startup, for screen reconstruction
def pump(duration):
    end = time.time() + duration
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.02)
        if r:
            try:
                data = os.read(fd, 1 << 20)
                if not data:
                    return
                s = data.decode("utf-8", "replace")
                out.append(s)
                all_out.append(s)
            except OSError:
                return

def text():
    return "".join(out)

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from tui_screen import screen_lines

SPINNER = "\u280b\u2819\u2839\u2838\u283c\u2834\u2826\u2827"

pump(1.0)  # startup + connect to mock

# --- activity spinner while the LLM is working (tool-call flow on the mock)
out.clear()
os.write(fd, b"hello\n")
pump(2.0)
t = text()
ok_spinner = any(c in t for c in SPINNER)
ok_busy_state = "working" in t

# --- engine perf stats (mock has /metrics; perf thread polls every 2 s)
# The TUI uses diff rendering: a row is only re-emitted when it changes, and
# the mock's metrics are static, so consecutive idle polls emit nothing new.
# Check the reconstructed screen (from the full stream) instead of the raw
# window: the perf bar shows "engine: ..." if any poll produced it.
out.clear()
pump(2.5)
_engine_screen = "\n".join(screen_lines("".join(all_out), rows, cols))
ok_engine = "engine:" in _engine_screen and "t/s" in _engine_screen

# --- /connect <url> to the stress server
out.clear()
os.write(fd, ("/connect " + STRESS + "\n").encode())
pump(1.5)
ok_connect = ("Connected: " + STRESS) in text()

# --- /connect with a bare host:port (scheme added automatically)
out.clear()
os.write(fd, ("/connect 127.0.0.1:8099\n").encode())
pump(1.5)
ok_connect_bare = ("Connected: " + MOCK) in text()

# --- /connect with an invalid URL
out.clear()
os.write(fd, b"/connect ftp://nope\n")
pump(0.8)
ok_invalid = "Invalid URL" in text()

# --- live perf stats while the stress server streams (1500 tokens, ~6 s)
out.clear()
os.write(fd, ("/connect " + STRESS + "\n").encode())
pump(1.5)
os.write(fd, b"go\n")
pump(3.0)
t = text()
ok_live = "live:" in t and "t/s" in t and "tok)" in t
ok_spinner2 = any(c in t for c in SPINNER)

# wait for the stream to finish
pump(5.0)

# --- scrollback: many messages, then PGUP reveals older ones
out.clear()
os.write(fd, ("/connect " + MOCK + "\n").encode())
pump(1.5)
for i in range(8):
    os.write(fd, ("msg%d\n" % i).encode())
    pump(1.3)
out.clear()  # only look at what appears after scrolling
os.write(fd, b"\x1b[5~")  # PGUP
pump(0.6)
t_after = text()
ok_scroll = ("msg0" in t_after) or ("msg1" in t_after)
# scroll back down
os.write(fd, b"\x1b[6~")  # PGDN
pump(0.4)

os.write(fd, b"/quit\n")  # Ctrl+C only aborts now; /quit exits
pump(0.5)
try:
    os.waitpid(pid, os.WNOHANG)
except ChildProcessError:
    pass
os.close(fd)

checks = {
    "Activity spinner while working": ok_spinner,
    "'working' state in status bar": ok_busy_state,
    "Engine perf stats when idle": ok_engine,
    "/connect <url>": ok_connect,
    "/connect bare host:port": ok_connect_bare,
    "/connect invalid URL rejected": ok_invalid,
    "Live t/s while generating": ok_live,
    "Spinner during long stream": ok_spinner2,
    "Scrollback: PGUP shows older messages": ok_scroll,
}
ok = True
for name, passed in checks.items():
    print(("PASS " if passed else "FAIL ") + name)
    ok = ok and passed
sys.exit(0 if ok else 1)