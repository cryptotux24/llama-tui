#!/usr/bin/env python3
"""Capture the 'live: X t/s' display over time during a fixed-rate stream,
to see whether the value converges to the true rate or keeps climbing."""
import os
import pty
import sys
import time
import re
import fcntl
import struct
import termios
import select

cols, rows = 100, 30
port = sys.argv[1] if len(sys.argv) > 1 else "8098"
ntok = int(sys.argv[2]) if len(sys.argv) > 2 else 1000

# Project root (two levels up from test/tools/), so the binary is found
# regardless of the current working directory.
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
BIN = os.path.join(ROOT, "llama-tui-dynamic")

pid, fd = pty.fork()
if pid == 0:
    os.environ["LLAMA_TUI_URL"] = "http://127.0.0.1:%s" % port
    os.environ["TERM"] = "xterm-256color"
    os.execv(BIN, [BIN])
fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

out = []
def pump(duration):
    end = time.time() + duration
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.02)
        if r:
            try:
                data = os.read(fd, 1 << 20)
                if not data:
                    return
                out.append((time.time(), data.decode("utf-8", "replace")))
            except OSError:
                return

pump(1.0)
os.write(fd, b"go\n")
pump(8.0)
os.write(fd, b"/quit\n")  # Ctrl+C only aborts now; /quit exits
pump(0.5)
try:
    os.waitpid(pid, os.WNOHANG)
except ChildProcessError:
    pass
os.close(fd)

# Extract "live: X t/s (N tok)" with timestamps, dedupe consecutive identical
seq = []
pat = re.compile(r"live: ([\d.]+) t/s \((\d+) tok\)")
for t, chunk in out:
    for m in pat.finditer(chunk):
        tps, tok = float(m.group(1)), int(m.group(2))
        if not seq or seq[-1][1] != tps or seq[-1][2] != tok:
            seq.append((t, tps, tok))

print("t(s)   tps      tokens")
t0 = seq[0][0] if seq else 0
for t, tps, tok in seq:
    print("%5.2f  %7.1f  %6d" % (t - t0, tps, tok))
if seq:
    print("\nfirst: %.1f t/s   last: %.1f t/s   (true rate ~250)" % (seq[0][1], seq[-1][1]))