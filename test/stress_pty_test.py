#!/usr/bin/env python3
"""Measures how fast llama-tui renders streamed tokens.

Starts the TUI in a pty, sends a chat message, and records timestamps of
every row rewrite (ESC[2K, emitted once per changed row) while the stress
server streams tokens. Reports: rewrite rate during streaming, total output
bytes, and whether all tokens arrived.
"""
import os
import pty
import sys
import time
import fcntl
import struct
import termios
import select

cols, rows = 100, 30
port = sys.argv[1] if len(sys.argv) > 1 else "8098"
ntok = int(sys.argv[2]) if len(sys.argv) > 2 else 1500
binary = sys.argv[3] if len(sys.argv) > 3 else "./llama-tui-dynamic"

pid, fd = pty.fork()
if pid == 0:
    os.environ["LLAMA_TUI_URL"] = "http://127.0.0.1:%s" % port
    os.environ["TERM"] = "xterm-256color"
    os.execv(binary, [binary])

fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

events = []
def pump(duration):
    end = time.time() + duration
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.02)
        if r:
            try:
                data = os.read(fd, 1 << 20)
                if not data:
                    return
                events.append((time.time(), data))
            except OSError:
                return

pump(1.0)  # startup + connect
t_send = time.time()
os.write(fd, b"go\n")

pump(8.0)  # let the stream finish

os.write(fd, b"/quit\n")  # Ctrl+C only aborts now; /quit exits
pump(0.5)
try:
    os.waitpid(pid, os.WNOHANG)
except ChildProcessError:
    pass
os.close(fd)

rewrites = [(t, d.count(b"\x1b[2K")) for t, d in events]
total_rewrites = sum(f for _, f in rewrites)
text = b"".join(d for _, d in events).decode("utf-8", "replace")

last_tok = "tok%d " % (ntok - 1)
print("total row rewrites: %d" % total_rewrites)
print("output bytes: %d" % len(text))
print("has last token (%s): %s" % (last_tok, last_tok in text))

# rewrite rate in the 2s window after sending
win = [(t, f) for t, f in rewrites if t_send + 0.3 <= t <= t_send + 2.3]
if win:
    dur = win[-1][0] - win[0][0]
    fr = sum(f for _, f in win)
    print("row rewrites in 2s window after send: %d (%.1f/s)" % (fr, fr / max(dur, 1e-9)))