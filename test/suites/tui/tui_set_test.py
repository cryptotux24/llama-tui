#!/usr/bin/env python3
"""Tests the /set command: runtime overrides of the LLAMA_TUI_* settings.

Phase 1 (mock server): the settings UI - confirmation messages, the
listing, prefix/case tolerance and the validation errors.
Phase 2 (toolloop server): a setting actually taking effect - the server
always answers with a tool call, so after /set MAX_TOOL_ROUNDS=2 the turn
must stop with "Tool round limit (2) reached".
"""
import sys

import os

# Allow running this suite standalone: put the test/ root on sys.path
# so the shared framework modules are importable.
sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30


def main() -> int:
    checks = Checks()

    # --------------------------------------- phase 1: settings UI
    with Server("mock_server.py") as url:
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS) as tui:
            tui.pump(1.0)  # startup + connect
            tui.send_line("/set MAX_TOOL_ROUNDS=123")        # -> confirmation
            tui.pump(0.6)
            tui.send_line("/set")                            # -> settings listing
            tui.pump(0.6)
            tui.send_line("/set LLAMA_TUI_HTTP_TIMEOUT=30")  # -> prefix stripped
            tui.pump(0.6)
            tui.send_line("/set scrollback=0")               # -> case-insensitive
            tui.pump(0.6)
            tui.send_line("/set FOO=1")                      # -> unknown setting
            tui.pump(0.6)
            tui.send_line("/set MAX_TOOL_ROUNDS=abc")        # -> invalid value
            tui.pump(0.6)
            tui.send_line("/set MAX_TOOL_ROUNDS")            # -> usage (no '=')
            tui.pump(0.6)

        clean = tui.screen_text()
        checks.expect_in("confirmation shown", "MAX_TOOL_ROUNDS = 123", clean)
        checks.expect_in("settings listing shown",
                         "Settings (change with /set NAME=value):", clean)
        checks.expect_in("listing reflects new value", "MAX_TOOL_ROUNDS = 123", clean)
        checks.expect_in("LLAMA_TUI_ prefix stripped", "HTTP_TIMEOUT = 30", clean)
        checks.expect_in("case-insensitive + unlimited", "SCROLLBACK = 0 (unlimited)", clean)
        checks.expect_in("unknown setting rejected", "Unknown setting: FOO", clean)
        checks.expect_in("invalid value rejected", "Invalid value for MAX_TOOL_ROUNDS", clean)
        checks.expect_in("usage without '=' shown", "Usage: /set NAME=value", clean)

    # --------------------------------------- phase 2: the value takes effect
    with Server("toolloop_server.py") as url:
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS) as tui:
            tui.pump(1.0)                                   # connect to toolloop
            tui.send_line("/set MAX_TOOL_ROUNDS=2")         # override at runtime
            tui.pump(0.5)
            tui.send_line("loop")                           # server answers w/ tool call
            tui.pump(4.0)                                   # let it hit the (new) limit

            checks.expect_in("set MAX_TOOL_ROUNDS takes effect",
                             "Tool round limit (2) reached", tui.text)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())