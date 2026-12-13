#!/usr/bin/env python3
"""Measures how fast llama-tui renders streamed tokens.

Starts the TUI in a pty against a self-hosted stress server, sends a chat
message, and records timestamps of every row rewrite (ESC[2K, emitted once
per changed row) while the server streams tokens. Reports: rewrite rate
during streaming, total output bytes, and whether all tokens arrived.

This is an informational measurement, not a pass/fail test.
"""
import fcntl
import os
import pty
import select
import struct
import sys
import termios
import time

# Allow running this suite standalone: put the test/ root on sys.path
# so the shared framework modules are importable.
sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import ROOT, Server

COLS, ROWS = 100, 30
NTOK = 1500
BIN = os.path.join(ROOT, "llama-tui-dynamic")


def main() -> int:
    with Server("stress_server.py", NTOK, 4) as url:
        pid, fd = pty.fork()
        if pid == 0:
            os.environ["LLAMA_TUI_URL"] = url
            os.environ["TERM"] = "xterm-256color"
            os.execv(BIN, [BIN])
        fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", ROWS, COLS, 0, 0))

        events = []

        def pump(duration):
            end = time.time() + duration
            while time.time() < end:
                r, _, _ = select.select([fd], [], [], 0.02)
                if r:
                    try:
                        data = os.read(fd, 1 << 20)
                    except OSError:
                        return
                    if not data:
                        return
                    events.append((time.time(), data))

        pump(1.0)               # startup + connect
        t_send = time.time()
        os.write(fd, b"go\n")
        pump(8.0)               # let the stream finish
        os.write(fd, b"/quit\n")
        pump(0.5)
        try:
            os.waitpid(pid, os.WNOHANG)
        except ChildProcessError:
            pass
        os.close(fd)

    rewrites = [(t, d.count(b"\x1b[2K")) for t, d in events]
    total_rewrites = sum(f for _, f in rewrites)
    text = b"".join(d for _, d in events).decode("utf-8", "replace")

    last_tok = f"tok{NTOK - 1} "
    print(f"total row rewrites: {total_rewrites}")
    print(f"output bytes: {len(text)}")
    print(f"has last token ({last_tok!r}): {last_tok in text}")

    # rewrite rate in the 2s window after sending
    win = [(t, f) for t, f in rewrites if t_send + 0.3 <= t <= t_send + 2.3]
    if win:
        dur = win[-1][0] - win[0][0]
        fr = sum(f for _, f in win)
        print(f"row rewrites in 2s window after send: {fr} ({fr / max(dur, 1e-9):.1f}/s)")
    return 0


if __name__ == "__main__":
    sys.exit(main())