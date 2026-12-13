#!/usr/bin/env python3
"""Comprehensive edge-case tests for llama-tui.

Covers the paths the basic suites do not: context trimming, the tool-round
limit, a connection dropped mid-stream, Ctrl+C aborting mid-stream, resize
during a stream, connection failure, env-var edge cases and /connect edge
cases. Each test starts the mock servers it needs (framework.Server), so the
suite is self-contained and needs no global server management.
"""
import sys

import os

# Allow running this suite standalone: put the test/ root on sys.path
# so the shared framework modules are importable.
sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30
BIN = "llama-tui-dynamic"


# ---------------------------------------------------------------- 1. context trimming
def test_context_trim(checks: Checks) -> None:
    with Server("trim_server.py") as url:
        with TuiApp(BIN, url=url) as tui:
            tui.pump(1.0)
            tui.send_line("hello")
            tui.pump(1.5)
            tui.send_line("hi")
            tui.pump(1.5)
            txt = tui.text
            checks.expect_in("context trim: 'Context limit reached' after history grows",
                             "Context limit reached", txt)
            checks.check("context trim: reports dropped messages",
                         "dropped" in txt and "kept" in txt)


# ---------------------------------------------------------------- 2. tool-round limit
def test_tool_round_limit(checks: Checks) -> None:
    with Server("toolloop_server.py") as url:
        with TuiApp(BIN, url=url, env={"LLAMA_TUI_MAX_TOOL_ROUNDS": "3"}) as tui:
            tui.pump(1.0)
            tui.send_line("loop")
            tui.pump(3.0)
            txt = tui.text
            checks.expect_in("tool-round limit: limit message shown",
                             "Tool round limit (3) reached", txt)
            # Reconstruct the final screen (works with full redraws as well as
            # diff rendering) and count the "Tool call: tick" lines: exactly 3.
            n_ticks = sum(1 for line in tui.screen() if "Tool call: tick" in line)
            checks.check("tool-round limit: tool executed exactly 3 times",
                         n_ticks == 3)


# ---------------------------------------------------------------- 3. connection dropped mid-stream
def test_drop_midstream(checks: Checks) -> None:
    with Server("drop_server.py") as url:
        with TuiApp(BIN, url=url) as tui:
            tui.pump(1.0)
            tui.send_line("go")
            tui.pump(2.0)
            txt = tui.text
            checks.check("drop mid-stream: partial tokens shown",
                         "hello" in txt and "world" in txt)
            checks.check("drop mid-stream: error reported",
                         "Request failed" in txt or "Connection closed" in txt
                         or "Error" in txt)
            checks.check("drop mid-stream: app still alive", tui.alive())
            # still usable afterwards
            tui.send_line("/props")
            tui.pump(1.0)
            checks.expect_in("drop mid-stream: still usable (/props works)",
                             "drop.gguf", tui.text)


# ---------------------------------------------------------------- 4. Ctrl+C aborts mid-stream
def test_abort_midstream(checks: Checks) -> None:
    with Server("stress_server.py", 1500, 4) as url:
        with TuiApp(BIN, url=url) as tui:
            tui.pump(1.0)
            tui.send_line("go")   # stress server streams ~6 s
            tui.pump(1.0)         # interrupt mid-stream
            tui.send("\x03")      # Ctrl+C -> abort the generation, app stays up
            tui.pump(2.0)
            txt = tui.text
            checks.expect_in("abort mid-stream: generation aborted",
                             "Generation aborted.", txt)
            checks.check("abort mid-stream: app still alive", tui.alive())
            # still usable afterwards
            tui.send_line("/props")
            tui.pump(1.0)
            checks.expect_in("abort mid-stream: still usable (/props works)",
                             "stress.gguf", tui.text)


# ---------------------------------------------------------------- 5. resize during a stream
def test_resize_midstream(checks: Checks) -> None:
    with Server("stress_server.py", 1500, 4) as url:
        with TuiApp(BIN, url=url) as tui:
            tui.pump(1.0)
            tui.send_line("go")
            tui.pump(0.5)
            tui.resize(60, 20)    # SIGWINCH while streaming
            tui.pump(0.5)
            tui.resize(120, 40)
            tui.pump(0.5)
            checks.check("resize mid-stream: app survives", tui.alive())


# ---------------------------------------------------------------- 6. connection failure
def test_connection_failure(checks: Checks) -> None:
    # A port nothing is listening on, plus a live mock to recover to.
    with Server("mock_server.py") as mock_url:
        dead_url = f"http://127.0.0.1:{_free_port()}"
        with TuiApp(BIN, url=dead_url) as tui:
            tui.pump(2.0)
            txt = tui.text
            checks.expect_in("connection failure: 'Connection failed' shown",
                             "Connection failed", txt)
            checks.check("connection failure: app stays usable", tui.alive())
            # recover by connecting to a live server
            tui.send_line(f"/connect {mock_url}")
            tui.pump(1.5)
            checks.expect_in("connection failure: /connect recovers",
                             f"Connected: {mock_url}", tui.text)


def _free_port() -> int:
    import socket
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


# ---------------------------------------------------------------- 7. env-var edge cases
def test_env_edge_cases(checks: Checks) -> None:
    with Server("mock_server.py") as url:
        # invalid values fall back to defaults; app must still work
        with TuiApp(BIN, url=url, env={
                "LLAMA_TUI_MAX_TOOL_ROUNDS": "abc",
                "LLAMA_TUI_SSE_TIMEOUT": "-5",
                "LLAMA_TUI_HTTP_TIMEOUT": "0",
                "LLAMA_TUI_SCROLLBACK": "notanumber"}) as tui:
            tui.pump(1.0)
            checks.expect_in("env edge cases: connects despite garbage values",
                             "Connected", tui.text)
            tui.send_line("hello")
            tui.pump(2.0)
            checks.expect_in("env edge cases: chat works despite garbage values",
                             "now", tui.text)

        # LLAMA_TUI_SCROLLBACK=0 means unlimited
        with TuiApp(BIN, url=url, env={"LLAMA_TUI_SCROLLBACK": "0"}) as tui:
            tui.pump(1.0)
            checks.expect_in("env edge cases: SCROLLBACK=0 (unlimited) starts",
                             "Connected", tui.text)


# ---------------------------------------------------------------- 8. /connect edge cases
def test_connect_edge_cases(checks: Checks) -> None:
    with Server("mock_server.py") as url:
        with TuiApp(BIN, url=url) as tui:
            tui.pump(1.0)
            # empty /connect reconnects to the same URL
            mark = tui.mark()
            tui.send_line("/connect")
            tui.pump(1.5)
            checks.expect_in("/connect (empty) reconnects to current URL",
                             f"Connected: {url}", tui.text_since(mark))
            # whitespace-only argument behaves like empty
            mark = tui.mark()
            tui.send("/connect    \n")
            tui.pump(1.5)
            checks.expect_in("/connect (whitespace) reconnects to current URL",
                             f"Connected: {url}", tui.text_since(mark))
            # a URL with spaces is rejected
            mark = tui.mark()
            tui.send_line("/connect not a url")
            tui.pump(1.0)
            checks.expect_in("/connect (spaces in URL) rejected",
                             "Invalid URL", tui.text_since(mark))
            # trailing slashes are stripped
            mark = tui.mark()
            tui.send_line(f"/connect {url}///")
            tui.pump(1.5)
            checks.expect_in("/connect (trailing slashes) normalizes URL",
                             f"Connected: {url}", tui.text_since(mark))


# ---------------------------------------------------------------- 9. multiple turns
def test_multiple_turns(checks: Checks) -> None:
    with Server("mock_server.py") as url:
        with TuiApp(BIN, url=url) as tui:
            tui.pump(1.0)
            for i in range(3):
                tui.send_line(f"msg{i}")
                tui.pump(1.5)
            txt = tui.text
            checks.check("multiple turns: all user messages shown",
                         all(f"msg{i}" in txt for i in range(3)))
            checks.check("multiple turns: all answers received",
                         txt.count("now.") >= 3)
            checks.check("multiple turns: app alive", tui.alive())


def test_command_history(checks: Checks) -> None:
    with Server("mock_server.py") as url:
        with TuiApp(BIN, url=url) as tui:
            tui.pump(1.0)
            tui.send_line("/props")
            tui.pump(1.0)
            # The command itself should now be recallable with the up arrow.
            tui.send("\x1b[A")
            tui.pump(0.5)
            input_lines = [l for l in tui.screen() if l.startswith("> ")]
            checks.check("command history: up arrow recalls the command",
                         any("/props" in l for l in input_lines))
            # A plain message is recalled the same way (regression guard).
            tui.send("\x1b[B\x1b[A")  # down (clears) then up
            tui.pump(0.3)


def main() -> int:
    checks = Checks()
    test_context_trim(checks)
    test_command_history(checks)
    test_tool_round_limit(checks)
    test_drop_midstream(checks)
    test_abort_midstream(checks)
    test_resize_midstream(checks)
    test_connection_failure(checks)
    test_env_edge_cases(checks)
    test_connect_edge_cases(checks)
    test_multiple_turns(checks)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())