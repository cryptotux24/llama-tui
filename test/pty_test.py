#!/usr/bin/env python3
"""PTY test: drive the llama-stats TUI in a pseudo-terminal.

Checks: alternate screen entered, frame rendered, keys work (h help,
p pause, q quit), terminal restored on exit.

Usage: pty_test.py [port]   (starts its own mock server)
"""
import os
import pty
import select
import socket
import subprocess
import sys
import time

os.chdir(os.path.dirname(os.path.abspath(__file__)) + "/..")

port = sys.argv[1] if len(sys.argv) > 1 else None
if port is None:
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = str(s.getsockname()[1])
    s.close()
url = f"http://127.0.0.1:{port}"

mock = subprocess.Popen([sys.executable, "test/stats_mock_server.py", port],
                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
time.sleep(0.5)

pid, fd = pty.fork()
if pid == 0:
    os.environ["TERM"] = "xterm-256color"
    os.execv("./llama-stats", ["llama-stats", url])

buf = b""
deadline = time.time() + 4.0
while time.time() < deadline:
    r, _, _ = select.select([fd], [], [], 0.2)
    if r:
        try:
            chunk = os.read(fd, 65536)
        except OSError:
            break
        if not chunk:
            break
        buf += chunk

def send(key: bytes):
    os.write(fd, key)
    time.sleep(0.4)

# Help overlay
send(b"h")
time.sleep(0.5)
# Pause
send(b"p")
time.sleep(0.5)
# Quit
send(b"q")

time.sleep(0.5)
try:
    while True:
        r, _, _ = select.select([fd], [], [], 0.3)
        if not r:
            break
        chunk = os.read(fd, 65536)
        if not chunk:
            break
        buf += chunk
except OSError:
    pass

_, status = os.waitpid(pid, os.WNOHANG)
text = buf.decode("utf-8", "replace")

fails = []
def check(name, cond):
    print(f"  {'ok' if cond else 'FAIL'} {name}")
    if not cond:
        fails.append(name)

check("entered alternate screen", "\x1b[?1049h" in text)
check("hid cursor", "\x1b[?25l" in text)
check("rendered header", "llama-stats" in text and url in text)
check("rendered health", "OK" in text)
check("rendered slots table", "DECODED" in text or "decoded" in text)
check("help overlay shown", "llama-stats keys" in text)
check("pause shown", "[paused]" in text)
check("left alternate screen", "\x1b[?1049l" in text)
check("showed cursor", "\x1b[?25h" in text)
check("exited cleanly", os.WIFEXITED(status) and os.WEXITSTATUS(status) == 0)

mock.terminate()
sys.exit(1 if fails else 0)