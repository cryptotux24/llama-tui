#!/usr/bin/env python3
"""Startet llama-tui in einem pty, sendet Tasten und prueft die Ausgabe.

Basic chat, tool-call flow, props, stream-derived turn stats and input
editing (cursor movement, insert at cursor, DEL).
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
    with Server("mock_server.py") as url:
        with TuiApp("llama-tui", url=url, cols=COLS, rows=ROWS) as tui:
            tui.pump(0.7)                  # startup + connection
            tui.send_line("/tools")        # show tools
            tui.pump(0.5)
            tui.send_line("/props")        # show props
            tui.pump(0.5)
            tui.send_line("Hallo")         # chat message (tool-call flow)
            tui.pump(1.5)
            # Edit the input line: type, move the cursor, insert, DEL.
            tui.send("abc")                # type -> "abc"
            tui.pump(0.3)
            tui.send("\x1b[D")             # left arrow: cursor one to the left
            tui.pump(0.2)
            tui.send("X")                  # insert at cursor -> "abXc"
            tui.pump(0.3)
            tui.send("\x01")               # CTRL+A: cursor to the start
            tui.pump(0.2)
            tui.send("Z")                  # -> "ZabXc"
            tui.pump(0.3)
            tui.send("\x1b[C\x1b[C")       # right arrow x2: cursor before the X
            tui.pump(0.2)
            tui.send("\x1b[3~")            # DEL: delete codepoint at cursor -> "Zabc"
            tui.pump(0.3)

        text = tui.text
        checks.expect_in("Title", "llama-tui", text)
        checks.expect_in("Connected", "Connected", text)
        checks.expect_in("Tools shown", "MCP servers", text)
        checks.expect_in("Tools shown (built-in)", "built-in (2 tools)", text)
        checks.expect_in("Props shown", "mock-model-Q4_K_M.gguf", text)
        # Stream-derived turn stats on the perf bar (usage + timings, no /metrics)
        checks.expect_in("Turn stats shown", "last: 5 tok", text)
        checks.expect_in("Turn stats shown (rate)", "50.0 t/s", text)
        checks.expect_in("Turn stats shown (prompt)", "prompt 24", text)
        checks.expect_in("Tool call executed", "Tool call", text)
        checks.expect_in("Tool result", "server time", text)
        checks.expect_in("Answer received", "now", text)
        checks.expect_in("Insert at cursor", "abXc", text)
        checks.expect_in("CTRL+A + insert", "ZabXc", text)
        checks.expect_in("DEL at cursor", "Zabc", text)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())