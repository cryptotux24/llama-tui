#!/usr/bin/env python3
"""Verify: when idle, the TUI rewrites no screen rows (selection-safe).

Row rewrites (ESC[2K) are what make terminals drop a mouse selection.
When idle the TUI may still emit a few bytes (cursor positioning for the
perf-bar refresh), but it must not rewrite any row.
"""
import os, pty, time, fcntl, struct, termios, select

pid, fd = pty.fork()
if pid == 0:
    os.environ["LLAMA_TUI_URL"] = "http://127.0.0.1:8099"
    os.environ["TERM"] = "xterm-256color"
    os.execv("./llama-tui-dynamic", ["./llama-tui-dynamic"])
fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 30, 100, 0, 0))

def drain(duration):
    """Return (bytes, row_rewrites) written by the TUI during `duration`."""
    total = 0
    rewrites = 0
    end = time.time() + duration
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.05)
        if r:
            try:
                data = os.read(fd, 1 << 20)
                if not data:
                    break
                total += len(data)
                rewrites += data.count(b"\x1b[2K")
            except OSError:
                break
    return total, rewrites

drain(3.0)                          # startup + connect + settle
idle_bytes, idle_rewrites = drain(5.0)   # idle window: no row rewrites allowed
print("idle: %d bytes, %d row rewrites in 5s window" % (idle_bytes, idle_rewrites))

# now generate: rows must be rewritten again (streaming updates the screen)
os.write(fd, b"hello\n")
busy_bytes, busy_rewrites = drain(3.0)
print("busy: %d bytes, %d row rewrites in 3s window" % (busy_bytes, busy_rewrites))

os.write(fd, b"/quit\n")  # Ctrl+C only aborts now; /quit exits
drain(1.0)
try:
    os.waitpid(pid, os.WNOHANG)
except ChildProcessError:
    pass
os.close(fd)

ok = idle_rewrites == 0 and busy_rewrites > 0
print("RESULT:", "PASS (idle rewrites no rows, busy streams)" if ok else "FAIL")
raise SystemExit(0 if ok else 1)