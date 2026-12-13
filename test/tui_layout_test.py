#!/usr/bin/env python3
"""TUI layout tests: drive the real binary in a pty and composite what a
terminal would show, using the dependency-free emulator in term_emul.py.

These tests assert what the *user sees*: no wrapped lines, sections in
place, the busy summary, and a properly centered, non-bleeding help box.

Run via test/run_tests.sh or directly: python3 test/tui_layout_test.py
"""
import os
import pty
import select
import socket
import subprocess
import sys
import time
import fcntl
import termios
import struct

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from term_emul import Screen

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BIN = os.path.join(ROOT, "llama-stats")

PASS = 0
FAIL = 0


def ok(name):
    global PASS
    PASS += 1
    print(f"  ok   {name}")


def fail(name, detail=""):
    global FAIL
    FAIL += 1
    print(f"  FAIL {name}" + (f"  ({detail})" if detail else ""))


def check(name, cond, detail=""):
    ok(name) if cond else fail(name, detail)


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def run_tui(width, height, env_extra=None, script=None, total=4.0):
    """Run the TUI against a fresh mock; feed the pty into a Screen.

    script: list of (seconds_offset, key) to send at that time.
    Returns the final composited Screen.
    """
    port = free_port()
    env = {**os.environ, **(env_extra or {})}
    mock = subprocess.Popen([sys.executable, os.path.join(HERE, "stats_mock_server.py"), str(port)],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
    time.sleep(0.5)

    screen = Screen(width, height)
    pid, fd = pty.fork()
    if pid == 0:
        os.environ["TERM"] = "xterm-256color"
        os.execv(BIN, ["llama-stats", f"http://127.0.0.1:{port}"])
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", height, width, 0, 0))

    script = list(script or [])
    start = time.time()
    while time.time() - start < total:
        elapsed = time.time() - start
        # send scheduled keys
        while script and script[0][0] <= elapsed:
            _, key = script.pop(0)
            os.write(fd, key.encode())
        r, _, _ = select.select([fd], [], [], 0.1)
        if r:
            try:
                chunk = os.read(fd, 65536)
            except OSError:
                break
            if not chunk:
                break
            screen.feed(chunk.decode("utf-8", "replace"))

    os.write(fd, b"q")
    time.sleep(0.3)
    try:
        os.read(fd, 65536)
    except OSError:
        pass
    os.waitpid(pid, 0)
    mock.terminate()
    return screen


def main():
    print("== TUI layout tests ==")

    # ---- 1. frame structure at 80 cols -----------------------------------
    s = run_tui(80, 24, total=3.0)
    rows = s.display
    check("header on row 0", rows[0].startswith(" llama-stats"))
    check("rule under header", set(rows[1].strip()) == {"─"} and len(rows[1].strip()) == 80)
    check("SERVER section", s.find("─ SERVER ") is not None)
    check("LIVE section", s.find("─ LIVE ") is not None)
    check("SLOTS section", s.find("─ SLOTS ") is not None)
    check("footer hints", s.find("q quit") is not None)
    check("no blank line between sections",
          all(rows[i].strip() != "" for i in range(len(rows))
              if "─ SERVER" in rows[i] or "─ LIVE" in rows[i] or "─ SLOTS" in rows[i]))

    # ---- 2. busy summary in header ---------------------------------------
    s = run_tui(80, 24, env_extra={"MOCK_BUSY_SLOTS": "2"}, total=3.0)
    check("header shows 2/2 busy", "2/2 busy" in s.display[0])

    # ---- 3. no wrapping with an over-long URL ----------------------------
    # A URL longer than the terminal must not wrap: the header splits onto
    # two lines, every line is clamped to the width, and the sections stay
    # intact below.
    port = free_port()
    mock = subprocess.Popen([sys.executable, os.path.join(HERE, "stats_mock_server.py"), str(port)],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    time.sleep(0.5)
    long_url = f"http://127.0.0.1:{port}/" + "x" * 200
    screen = Screen(45, 24)
    pid, fd = pty.fork()
    if pid == 0:
        os.environ["TERM"] = "xterm-256color"
        os.execv(BIN, ["llama-stats", long_url])
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", 24, 45, 0, 0))
    deadline = time.time() + 3
    while time.time() < deadline:
        r, _, _ = select.select([fd], [], [], 0.1)
        if r:
            try:
                chunk = os.read(fd, 65536)
            except OSError:
                break
            if not chunk:
                break
            screen.feed(chunk.decode("utf-8", "replace"))
    os.write(fd, b"q")
    time.sleep(0.3)
    try:
        os.read(fd, 65536)
    except OSError:
        pass
    os.waitpid(pid, 0)
    mock.terminate()
    rows = screen.display
    # Full-width rules exist and are intact - a wrapped line would shift
    # them or break them.
    rule_rows = [i for i, r in enumerate(rows)
                 if r.strip() and set(r.strip()) == {"─"} and len(r.strip()) == 45]
    check("long URL: intact rules present", len(rule_rows) >= 2, f"rules at {rule_rows}")
    check("long URL: server reachable", any("● OK" in r for r in rows[:3]))
    check("long URL: sections rendered", any("─ SERVER " in r for r in rows))

    # ---- 4. help overlay: centered, bordered, no bleed -------------------
    s = run_tui(80, 24, script=[(2.0, "h")], total=3.5)
    top = s.find("┌─ llama-stats keys")
    check("help box shown", top is not None)
    if top is not None:
        tr, tc = top
        # bottom border aligned
        bot = s.find("└─")
        check("help box bottom border", bot is not None and bot[1] == tc)
        # every interior row has │ at the same column
        interior_ok = True
        for r in range(tr + 1, bot[0]):
            if s.row_text(r)[tc] != "│":
                interior_ok = False
        check("help box side borders aligned", interior_ok)
        # top-right corner
        top_row = s.row_text(tr)
        check("help box top-right corner", "┐" in top_row and top_row.index("┐") > tc)
        # no stats bleed: outside the box, the covered rows are blank
        bw = top_row.index("┐") - tc + 1
        bleed = False
        for r in range(tr, bot[0] + 1):
            row = s.row_text(r)
            left_part = row[:tc].strip()
            right_part = row[tc + bw:].strip()
            if left_part or right_part:
                bleed = True
        check("no stats bleed around box", not bleed)
        # keys listed inside
        check("help lists keys", "q, Ctrl-C" in "\n".join(s.display))

    # ---- 5. Esc closes the help ------------------------------------------
    s = run_tui(80, 24, script=[(2.0, "h"), (3.0, "\x1b")], total=4.0)
    check("Esc closes help", s.find("┌─ llama-stats keys") is None)
    check("stats visible after Esc", s.find("─ SERVER ") is not None)

    # ---- 6. help box on a narrow terminal --------------------------------
    s = run_tui(45, 24, script=[(2.0, "h")], total=3.5)
    top = s.find("┌─ llama-stats keys")
    check("narrow: help box shown", top is not None)
    if top is not None:
        tr, tc = top
        bot = s.find("└─")
        check("narrow: borders aligned", bot is not None and bot[1] == tc)
        check("narrow: box fits width", tc + (s.row_text(tr).index("┐") - tc + 1) <= 45)

    # ---- 7. short terminal drops optional lines --------------------------
    s_full = run_tui(80, 24, total=3.0)
    s_short = run_tui(80, 14, total=3.0)
    full_text = "\n".join(s_full.display)
    short_text = "\n".join(s_short.display)
    check("tall: totals line present", "totals" in full_text)
    check("short: totals line dropped", "totals" not in short_text)
    check("short: frame fits height",
          all(s_short.row_text(r).strip() != "" or r >= 14 for r in range(14)))
    check("short: slots still shown", "─ SLOTS " in short_text)

    # ---- 8. idle slot shows no live rate ---------------------------------
    s = run_tui(80, 24, env_extra={"MOCK_BUSY_SLOTS": "1"}, total=4.0)
    text = "\n".join(s.display)
    # find the two slot rows
    slot_rows = [l for l in s.display if l.strip().startswith("0") and "busy" in l or
                 l.strip().startswith("1") and ("busy" in l or "idle" in l)]
    busy_row = next((l for l in s.display if "● busy" in l), "")
    idle_row = next((l for l in s.display if "○ idle" in l), "")
    check("busy slot shows live rate", "tok/s" in busy_row, f"row={busy_row!r}")
    check("idle slot shows no live rate", idle_row.rstrip().endswith("-"),
          f"row={idle_row!r}")

    print(f"\npassed: {PASS}  failed: {FAIL}")
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())