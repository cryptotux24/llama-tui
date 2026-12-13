#!/usr/bin/env python3
"""PTY test: drive the llama-stats TUI in a pseudo-terminal.

Checks: alternate screen entered, frame rendered, keys work (h help,
p pause, q quit), terminal restored on exit.
"""
import sys

import os

# Allow running this suite standalone: put the test/ root on sys.path
# so the shared framework modules are importable.
sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp


def main() -> int:
    checks = Checks()
    with Server("stats_mock_server.py") as url:
        # llama-stats takes the URL as an argument and quits on "q".
        with TuiApp("llama-stats", args=[url], cols=100, rows=30,
                    quit_seq="q") as tui:
            tui.pump(4.0)          # let it render a few frames
            tui.send("h")          # help overlay
            tui.pump(0.5)
            tui.send("p")          # pause
            tui.pump(0.5)

        text = tui.text
        checks.expect_in("entered alternate screen", "\x1b[?1049h", text)
        checks.expect_in("hid cursor", "\x1b[?25l", text)
        checks.expect_in("rendered header", "llama-stats", text)
        checks.expect_in("rendered header (url)", url, text)
        checks.expect_in("rendered health", "OK", text)
        checks.check("rendered slots table",
                     "DECODED" in text or "decoded" in text)
        checks.expect_in("help overlay shown", "llama-stats keys", text)
        checks.expect_in("pause shown", "[paused]", text)
        checks.expect_in("left alternate screen", "\x1b[?1049l", text)
        checks.expect_in("showed cursor", "\x1b[?25h", text)
        checks.check("exited cleanly", tui.exit_code == 0)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())