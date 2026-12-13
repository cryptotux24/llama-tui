#!/usr/bin/env python3
"""Regression test for the live tokens/s display.

reason_server streams a slow reasoning phase (~30 tok/s) then a fast answer
phase (~250 tok/s). The live rate must track the *present* speed, so during
the answer phase it has to climb to near the true rate.

The old implementation showed the average since the first token, which is
dominated by the slow reasoning phase and stays far below the true rate -
this test fails for that behaviour (max rate would be ~140 instead of ~240)."""
import os
import pty
import sys
import time
import re
import fcntl
import struct
import termios
import select

COLS, ROWS = 100, 30
PORT = "8093"

pid, fd = pty.fork()
if pid == 0:
    os.environ["LLAMA_TUI_URL"] = "http://127.0.0.1:%s" % PORT
    os.environ["TERM"] = "xterm-256color"
    os.execv("./llama-tui-dynamic", ["./llama-tui-dynamic"])
fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))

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
                out.append(data.decode("utf-8", "replace"))
            except OSError:
                return

pump(1.0)
os.write(fd, b"go\n")
pump(7.0)  # reasoning (~2 s) + answer (~2 s) + margin
os.write(fd, b"/quit\n")  # Ctrl+C only aborts now; /quit exits
pump(0.5)
try:
    os.waitpid(pid, os.WNOHANG)
except ChildProcessError:
    pass
os.close(fd)

text = "".join(out)
rates = [float(m.group(1)) for m in re.finditer(r"live: ([\d.]+) t/s", text)]
max_rate = max(rates) if rates else 0.0

# During the answer phase the window rate must reach near the true 250 tok/s.
# The old cumulative average would peak around ~140 here.
ok = max_rate > 200.0
print(("PASS " if ok else "FAIL ") +
      "live rate tracks present speed (max %.1f t/s, need > 200)" % max_rate)
sys.exit(0 if ok else 1)