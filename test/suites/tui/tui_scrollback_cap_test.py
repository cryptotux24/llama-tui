#!/usr/bin/env python3
"""Scrollback buffer cap: with a tiny LLAMA_TUI_SCROLLBACK the app must stay
alive and usable after the buffer has been trimmed many times over."""
import sys

import os

# Allow running this suite standalone: put the test/ root on sys.path
# so the shared framework modules are importable.
sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp


def main() -> int:
    checks = Checks()
    with Server("mock_server.py") as url:
        with TuiApp("llama-tui-dynamic", url=url,
                    env={"LLAMA_TUI_SCROLLBACK": "30"}) as tui:  # tiny buffer
            tui.pump(1.0)
            # far more messages than the buffer can hold -> repeated trimming
            for i in range(20):
                tui.send_line(f"m{i}")
                tui.pump(1.1)
            # the app must still work after all that trimming
            tui.send_line("still works")
            tui.pump(2.0)

        text = tui.text
        checks.expect_in("scrollback cap: connected", "Connected", text)
        checks.expect_in("scrollback cap: app alive and usable after heavy trimming",
                         "still works", text)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())