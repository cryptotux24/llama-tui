#!/usr/bin/env python3
"""Regression test for /tools formatting: long descriptions must be cut to at
most 2 lines and ellipsised, short ones shown in full, and tools without a
description must not show a dangling " - "."""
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
os.write(fd, b"/tools\n")
pump(1.5)
os.write(fd, b"\x03")
pump(0.5)
try:
    os.waitpid(pid, os.WNOHANG)
except ChildProcessError:
    pass
os.close(fd)

import re
text = "".join(out)
frame = text.split("\x1b[H")[-1]
clean = re.sub(r"\x1b\[[0-9;]*[A-Za-z]", "", frame)

checks = {
    "header shown": "Available server tools (4):" in clean,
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