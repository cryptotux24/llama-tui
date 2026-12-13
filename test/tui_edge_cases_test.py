#!/usr/bin/env python3
"""Comprehensive edge-case tests for llama-tui.

Covers the paths the basic suites do not: context trimming, the tool-round
limit, a connection dropped mid-stream, Ctrl+C aborting mid-stream, resize
during a stream, connection failure, env-var edge cases and /connect edge cases.

Requires the helper servers on ports 8094-8098 (see test/)."""
import os
import pty
import sys
import time
import fcntl
import struct
import termios
import select
import signal

COLS, ROWS = 100, 30
BIN = "./llama-tui-dynamic"


class Tui:
    """Runs llama-tui in a pty and records its output."""

    def __init__(self, env=None, cols=COLS, rows=ROWS):
        self.out = []
        self.pid, self.fd = pty.fork()
        if self.pid == 0:
            e = dict(os.environ)
            e["TERM"] = "xterm-256color"
            if env:
                e.update(env)
            for k, v in e.items():
                os.environ[k] = v
            os.execv(BIN, [BIN])
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ,
                    struct.pack("HHHH", rows, cols, 0, 0))

    def pump(self, duration):
        end = time.time() + duration
        while time.time() < end:
            r, _, _ = select.select([self.fd], [], [], 0.02)
            if r:
                try:
                    data = os.read(self.fd, 1 << 20)
                    if not data:
                        return
                    self.out.append(data.decode("utf-8", "replace"))
                except OSError:
                    return

    def send(self, s):
        os.write(self.fd, s.encode() if isinstance(s, str) else s)

    def text(self):
        return "".join(self.out)

    def resize(self, cols, rows):
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ,
                    struct.pack("HHHH", rows, cols, 0, 0))

    def alive(self):
        try:
            pid, _ = os.waitpid(self.pid, os.WNOHANG)
            return pid == 0
        except ChildProcessError:
            return False

    def close(self):
        try:
            os.write(self.fd, b"/quit\n")  # Ctrl+C only aborts now; /quit exits
            self.pump(0.5)
        except OSError:
            pass
        try:
            os.waitpid(self.pid, 0)
        except ChildProcessError:
            pass
        try:
            os.close(self.fd)
        except OSError:
            pass


results = []


def check(name, passed):
    results.append((name, passed))
    print(("PASS " if passed else "FAIL ") + name)


# ---------------------------------------------------------------- 1. context trimming
def test_context_trim():
    t = Tui(env={"LLAMA_TUI_URL": "http://127.0.0.1:8096"})
    t.pump(1.0)
    t.send("hello\n")
    t.pump(1.5)
    t.send("hi\n")
    t.pump(1.5)
    txt = t.text()
    check("context trim: 'Context limit reached' after history grows",
          "Context limit reached" in txt)
    check("context trim: reports dropped messages",
          "dropped" in txt and "kept" in txt)
    t.close()


# ---------------------------------------------------------------- 2. tool-round limit
def test_tool_round_limit():
    t = Tui(env={"LLAMA_TUI_URL": "http://127.0.0.1:8095",
                 "LLAMA_TUI_MAX_TOOL_ROUNDS": "3"})
    t.pump(1.0)
    t.send("loop\n")
    t.pump(3.0)
    txt = t.text()
    check("tool-round limit: limit message shown",
          "Tool round limit (3) reached" in txt)
    # Reconstruct the final screen (works with full redraws as well as diff
    # rendering) and count the "Tool call: tick" lines on it: exactly 3.
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
    from tui_screen import screen_lines
    lines = screen_lines(txt, ROWS, COLS)
    n_ticks = sum(1 for l in lines if "Tool call: tick" in l)
    check("tool-round limit: tool executed exactly 3 times",
          n_ticks == 3)
    t.close()


# ---------------------------------------------------------------- 3. connection dropped mid-stream
def test_drop_midstream():
    t = Tui(env={"LLAMA_TUI_URL": "http://127.0.0.1:8094"})
    t.pump(1.0)
    t.send("go\n")
    t.pump(2.0)
    txt = t.text()
    check("drop mid-stream: partial tokens shown", "hello" in txt and "world" in txt)
    check("drop mid-stream: error reported",
          "Request failed" in txt or "Connection closed" in txt or "Error" in txt)
    check("drop mid-stream: app still alive", t.alive())
    # still usable afterwards
    t.send("/props\n")
    t.pump(1.0)
    check("drop mid-stream: still usable (/props works)",
          "drop.gguf" in t.text())
    t.close()


# ---------------------------------------------------------------- 4. Ctrl+C aborts mid-stream
def test_abort_midstream():
    t = Tui(env={"LLAMA_TUI_URL": "http://127.0.0.1:8098"})
    t.pump(1.0)
    t.send("go\n")          # stress server streams ~6 s
    t.pump(1.0)             # interrupt mid-stream
    t.send("\x03")          # Ctrl+C -> abort the generation, app stays up
    t.pump(2.0)
    txt = t.text()
    check("abort mid-stream: generation aborted", "Generation aborted." in txt)
    check("abort mid-stream: app still alive", t.alive())
    # still usable afterwards
    t.send("/props\n")
    t.pump(1.0)
    check("abort mid-stream: still usable (/props works)",
          "stress.gguf" in t.text())
    t.close()


# ---------------------------------------------------------------- 5. resize during a stream
def test_resize_midstream():
    t = Tui(env={"LLAMA_TUI_URL": "http://127.0.0.1:8098"})
    t.pump(1.0)
    t.send("go\n")
    t.pump(0.5)
    t.resize(60, 20)        # SIGWINCH while streaming
    t.pump(0.5)
    t.resize(120, 40)
    t.pump(0.5)
    check("resize mid-stream: app survives", t.alive())
    t.close()


# ---------------------------------------------------------------- 6. connection failure
def test_connection_failure():
    t = Tui(env={"LLAMA_TUI_URL": "http://127.0.0.1:8097"})  # nothing listening
    t.pump(2.0)
    txt = t.text()
    check("connection failure: 'Connection failed' shown",
          "Connection failed" in txt)
    check("connection failure: app stays usable", t.alive())
    # recover by connecting to a live server
    t.send("/connect http://127.0.0.1:8099\n")
    t.pump(1.5)
    check("connection failure: /connect recovers",
          "Connected: http://127.0.0.1:8099" in t.text())
    t.close()


# ---------------------------------------------------------------- 7. env-var edge cases
def test_env_edge_cases():
    # invalid values fall back to defaults; app must still work
    t = Tui(env={"LLAMA_TUI_URL": "http://127.0.0.1:8099",
                 "LLAMA_TUI_MAX_TOOL_ROUNDS": "abc",
                 "LLAMA_TUI_SSE_TIMEOUT": "-5",
                 "LLAMA_TUI_HTTP_TIMEOUT": "0",
                 "LLAMA_TUI_SCROLLBACK": "notanumber"})
    t.pump(1.0)
    check("env edge cases: connects despite garbage values",
          "Connected" in t.text())
    t.send("hello\n")
    t.pump(2.0)
    check("env edge cases: chat works despite garbage values",
          "now" in t.text())
    t.close()

    # LLAMA_TUI_SCROLLBACK=0 means unlimited
    t = Tui(env={"LLAMA_TUI_URL": "http://127.0.0.1:8099",
                 "LLAMA_TUI_SCROLLBACK": "0"})
    t.pump(1.0)
    check("env edge cases: SCROLLBACK=0 (unlimited) starts",
          "Connected" in t.text())
    t.close()


# ---------------------------------------------------------------- 8. /connect edge cases
def test_connect_edge_cases():
    t = Tui(env={"LLAMA_TUI_URL": "http://127.0.0.1:8099"})
    t.pump(1.0)
    # empty /connect reconnects to the same URL
    t.out.clear()
    t.send("/connect\n")
    t.pump(1.5)
    check("/connect (empty) reconnects to current URL",
          "Connected: http://127.0.0.1:8099" in t.text())
    # whitespace-only argument behaves like empty
    t.out.clear()
    t.send("/connect    \n")
    t.pump(1.5)
    check("/connect (whitespace) reconnects to current URL",
          "Connected: http://127.0.0.1:8099" in t.text())
    # a URL with spaces is rejected
    t.out.clear()
    t.send("/connect not a url\n")
    t.pump(1.0)
    check("/connect (spaces in URL) rejected", "Invalid URL" in t.text())
    # trailing slashes are stripped
    t.out.clear()
    t.send("/connect http://127.0.0.1:8099///\n")
    t.pump(1.5)
    check("/connect (trailing slashes) normalizes URL",
          "Connected: http://127.0.0.1:8099" in t.text())
    t.close()


# ---------------------------------------------------------------- 9. multiple turns
def test_multiple_turns():
    t = Tui(env={"LLAMA_TUI_URL": "http://127.0.0.1:8099"})
    t.pump(1.0)
    for i in range(3):
        t.send("msg%d\n" % i)
        t.pump(1.5)
    txt = t.text()
    check("multiple turns: all user messages shown",
          all(("msg%d" % i) in txt for i in range(3)))
    check("multiple turns: all answers received",
          txt.count("now.") >= 3)
    check("multiple turns: app alive", t.alive())
    t.close()


if __name__ == "__main__":
    test_context_trim()
    test_tool_round_limit()
    test_drop_midstream()
    test_abort_midstream()
    test_resize_midstream()
    test_connection_failure()
    test_env_edge_cases()
    test_connect_edge_cases()
    test_multiple_turns()

    failed = [n for n, ok in results if not ok]
    print("\n%d/%d checks passed" % (len(results) - len(failed), len(results)))
    sys.exit(1 if failed else 0)