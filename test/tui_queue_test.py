#!/usr/bin/env python3
"""Tests the /run prompt queue.

/run <prompt> queues one prompt; each queued prompt runs as its own chat
turn with a fresh context (the history is reset before the turn). /queue
lists the queue, /queue rm <n> removes one entry, CTRL+C kills the whole
queue and /clear clears everything (history, queue, screen).

Requires test/queue_server.py running on port 8090.
"""
import json
import os
import pty
import sys
import time
import fcntl
import struct
import termios
import select
import urllib.request

PORT = 8090
URL = "http://127.0.0.1:%d" % PORT

results = []
def check(name, passed):
    results.append((name, passed))
    print(("PASS " if passed else "FAIL ") + name)

def spawn():
    pid, fd = pty.fork()
    if pid == 0:
        os.environ["LLAMA_TUI_URL"] = URL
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

def server_requests():
    with urllib.request.urlopen(URL + "/requests", timeout=5) as r:
        return json.loads(r.read())

def server_reset():
    urllib.request.urlopen(URL + "/reset", timeout=5).read()

pid, fd = spawn()
out = []
pump = make_pumper(fd, out)
pump(1.0)  # startup + connect

def send(cmd, wait=0.15):
    os.write(fd, (cmd + "\n").encode())
    pump(wait)

# ------------------------- phase 1: three queued prompts, fresh contexts
server_reset()
mark = len(out)
send("/run alpha")   # starts a worker immediately
send("/run beta")    # queued while the worker is busy
send("/run gamma")   # queued
pump(6.0)            # 3 turns x ~1.2 s + margin
phase = "".join(out[mark:])

reqs = server_requests()
check("three requests reached the server", len(reqs) == 3)
check("every prompt ran with a fresh context (1 message)",
      all(r["n_messages"] == 1 for r in reqs))
check("prompts ran in queue order",
      [r["last_user"] for r in reqs] == ["alpha", "beta", "gamma"])
# The echo shows the queue depth at queue time. alpha is popped immediately
# by the worker it started, so beta is queued as depth 1 and gamma as depth 2
# (alpha's turn takes ~1.2 s, far longer than the send interval).
check("queue depth echoed",
      "Queued (1): alpha" in phase and "Queued (1): beta" in phase
      and "Queued (2): gamma" in phase)
check("fresh-context separators shown",
      phase.count("new chat (fresh context)") == 2)
check("each prompt echoed when it starts",
      "You: alpha" in phase and "You: beta" in phase and "You: gamma" in phase)

# ------------------------- phase 2: /queue lists, /queue rm removes
server_reset()
mark = len(out)
send("/run p1")      # starts immediately
send("/run p2")      # queued
send("/run p3")      # queued
send("/queue")       # lists the waiting prompts (p2, p3)
pump(0.4)
phase = "".join(out[mark:])
check("queue lists waiting prompts", "1. p2" in phase and "2. p3" in phase)

send("/queue rm 1")  # removes p2
pump(0.4)
phase = "".join(out[mark:])
check("rm removes the entry", "Removed: p2" in phase)

send("/queue rm 9")  # out of range
pump(0.3)
phase = "".join(out[mark:])
check("rm rejects out-of-range index", "No prompt 9 in the queue" in phase)

pump(5.0)            # let p1 and p3 finish
reqs = server_requests()
check("removed prompt never ran",
      [r["last_user"] for r in reqs] == ["p1", "p3"])

# ------------------------- phase 3: CTRL+C kills the whole queue
server_reset()
mark = len(out)
send("/run c1")      # starts immediately
send("/run c2")      # queued
send("/run c3")      # queued
os.write(fd, b"\x03")  # CTRL+C
pump(0.4)
phase = "".join(out[mark:])
check("ctrl+c reports the queue was cleared", "queue cleared" in phase)

pump(3.0)
reqs = server_requests()
check("queued prompts killed by ctrl+c",
      [r["last_user"] for r in reqs] == ["c1"])

# ------------------------- phase 4: /clear clears everything
server_reset()
mark = len(out)
send("/run d1")      # starts immediately
send("/run d2")      # queued
send("/clear")       # clears history, queue and screen; aborts d1
pump(0.4)
send("/queue")
pump(0.4)
phase = "".join(out[mark:])
check("clear emptied the queue", "Queue is empty." in phase)

pump(3.0)
reqs = server_requests()
check("clear stopped the batch (d2 never ran)",
      [r["last_user"] for r in reqs] == ["d1"])

os.write(fd, b"/quit\n")
pump(0.5)
try:
    os.waitpid(pid, os.WNOHANG)
except ChildProcessError:
    pass
os.close(fd)

failed = [n for n, ok in results if not ok]
print("\n%d/%d checks passed" % (len(results) - len(failed), len(results)))
sys.exit(1 if failed else 0)