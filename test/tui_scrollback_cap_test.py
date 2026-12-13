#!/usr/bin/env python3
"""Scrollback buffer cap: with a tiny LLAMA_TUI_SCROLLBACK the app must stay
alive and usable after the buffer has been trimmed many times over."""
import os
import pty
import sys
import time
import fcntl
import struct
import termios
import select

pid, fd = pty.fork()
if pid == 0:
    os.environ["LLAMA_TUI_URL"] = "http://127.0.0.1:8099"
    os.environ["LLAMA_TUI_SCROLLBACK"] = "30"  # tiny buffer -> constant trimming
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
# far more messages than the buffer can hold -> repeated trimming
for i in range(20):
    os.write(fd, ("m%d\n" % i).encode())
    pump(1.1)
# the app must still work after all that trimming
os.write(fd, b"still works\n")
pump(2.0)
os.write(fd, b"/quit\n")  # Ctrl+C only aborts now; /quit exits
pump(0.5)
try:
    os.waitpid(pid, os.WNOHANG)
except ChildProcessError:
    pass
os.close(fd)

t = "".join(out)
ok = "still works" in t and "Connected" in t
print(("PASS " if ok else "FAIL ") + "scrollback cap: app alive and usable after heavy trimming")
sys.exit(0 if ok else 1)