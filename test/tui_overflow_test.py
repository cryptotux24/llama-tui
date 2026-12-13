#!/usr/bin/env python3
"""Regressionstest: Eingabezeile und History muessen auch dann sichtbar
bleiben, wenn der Chat den Bildschirm ueberfuellt (Overflow).

Frueher wurde bei ueberlaufendem Chat die Eingabezeile nicht gerendert
(off-by-one im Layout) - der Nutzer sah nur den Cursor, und per Pfeil
hervolgter Text war unsichtbar, obwohl Enter ihn trotzdem absendete.
"""
import os
import pty
import sys
import time
import fcntl
import struct
import termios
import select

cols, rows = 100, 10  # kleiner Terminal -> Chat laeuft ueber
pid, fd = pty.fork()
if pid == 0:
    os.environ["LLAMA_TUI_URL"] = "http://127.0.0.1:8099"
    os.environ["TERM"] = "xterm-256color"
    os.execv("./llama-tui", ["./llama-tui"])

fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", rows, cols, 0, 0))

out = []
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

pump(0.7)
# genug Nachrichten, damit der Chat-Bereich ueberlaeuft
for _ in range(5):
    os.write(fd, b"Hallo\n")
    pump(1.2)

# tippen: muss in der Eingabezeile sichtbar sein
os.write(fd, b"TESTME")
pump(0.4)
ok_typing = "> TESTME" in "".join(out)

# History: Pfeil hoch -> letzter Input muss sichtbar sein
os.write(fd, b"\x1b[A")
pump(0.4)
text = "".join(out)
ok_hist = "> Hallo" in text

# Overflow-Marker muss erscheinen
ok_marker = "older messages above" in text

os.write(fd, b"/quit\n")  # Ctrl+C only aborts now; /quit exits
pump(0.5)
try:
    os.waitpid(pid, os.WNOHANG)
except ChildProcessError:
    pass
os.close(fd)

checks = {
    "Eingabe sichtbar bei Overflow": ok_typing,
    "History sichtbar bei Overflow": ok_hist,
    "Overflow-Marker sichtbar": ok_marker,
}
ok = True
for name, passed in checks.items():
    print(("PASS " if passed else "FAIL ") + name)
    ok = ok and passed
sys.exit(0 if ok else 1)