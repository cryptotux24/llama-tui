#!/usr/bin/env python3
"""Startet llama-tui in einem pty, sendet Tasten und prüft die Ausgabe."""
import os
import pty
import sys
import time
import fcntl
import struct
import termios
import select

cols, rows = 100, 30
pid, fd = pty.fork()
if pid == 0:
    os.environ["LLAMA_TUI_URL"] = "http://127.0.0.1:8099"
    os.environ["TERM"] = "xterm-256color"
    os.environ["LINES"] = str(rows)
    os.environ["COLUMNS"] = str(cols)
    os.execv("./llama-tui", ["./llama-tui"])

fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

def pump(duration):
    end = time.time() + duration
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.05)
        if r:
            try:
                data = os.read(fd, 65536)
                if not data:
                    return
                out.append(data.decode("utf-8", "replace"))
            except OSError:
                return

out = []
pump(0.7)                      # Start + Verbindung
os.write(fd, b"/tools\n")      # Tools anzeigen
pump(0.5)
os.write(fd, b"/props\n")      # Props anzeigen
pump(0.5)
os.write(fd, b"Hallo\n")       # Chat-Nachricht (Tool-Call-Flow)
pump(1.5)
# Editieren der Eingabezeile: Tippen, Cursormovement, Einfuegen, DEL
os.write(fd, b"abc")           # tippen -> "abc"
pump(0.3)
os.write(fd, b"\x1b[D")        # Pfeil links: Cursor eins nach links
pump(0.2)
os.write(fd, b"X")             # Einfuegen an Cursorposition -> "abXc"
pump(0.3)
os.write(fd, b"\x01")          # Ctrl+A: Cursor zum Anfang
pump(0.2)
os.write(fd, b"Z")             # -> "ZabXc"
pump(0.3)
os.write(fd, b"\x1b[C\x1b[C")  # Pfeil rechts x2: Cursor vor das X
pump(0.2)
os.write(fd, b"\x1b[3~")       # DEL: Codepoint an Cursor loeschen -> "Zabc"
pump(0.3)
os.write(fd, b"/quit\n")       # Beenden
pump(0.7)

try:
    pid_done, status = os.waitpid(pid, os.WNOHANG)
    if not pid_done:
        os.write(fd, b"/quit\n")  # Ctrl+C only aborts now; /quit exits
        pump(0.5)
        pid_done, status = os.waitpid(pid, 0)
except ChildProcessError:
    pass

text = "".join(out)
os.close(fd)

checks = {
    "Title": "llama-tui" in text,
    "Connected": "Connected" in text,
    "Tools shown": "MCP servers" in text and "built-in (2 tools)" in text,
    "Props shown": "mock-model-Q4_K_M.gguf" in text,
    # Stream-derived turn stats on the perf bar (usage + timings, no /metrics)
    "Turn stats shown": "last: 5 tok" in text and "50.0 t/s" in text and "prompt 24" in text,
    "Tool call executed": "Tool call" in text,
    "Tool result": "server time" in text,
    "Answer received": "now" in text,
    "Insert at cursor": "abXc" in text,
    "Ctrl+A + insert": "ZabXc" in text,
    "DEL at cursor": "Zabc" in text,
}
ok = True
for name, passed in checks.items():
    print(("PASS " if passed else "FAIL ") + name)
    ok = ok and passed
print("exit-status:", status)
sys.exit(0 if ok else 1)