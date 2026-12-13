#!/usr/bin/env python3
"""Verify: when idle, the TUI rewrites no screen rows (selection-safe).

Row rewrites (ESC[2K) are what make terminals drop a mouse selection.
When idle the TUI may still emit a few bytes (cursor positioning for the
perf-bar refresh), but it must not rewrite any row.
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
    with Server("mock_server.py") as url:
        with TuiApp("llama-tui-dynamic", url=url) as tui:
            tui.pump(3.0)                               # startup + connect + settle
            idle_bytes, idle_rewrites = tui.pump(5.0)   # idle window: no rewrites allowed
            print(f"idle: {idle_bytes} bytes, {idle_rewrites} row rewrites in 5s window")

            # now generate: rows must be rewritten again (streaming updates the screen)
            tui.send_line("hello")
            busy_bytes, busy_rewrites = tui.pump(3.0)
            print(f"busy: {busy_bytes} bytes, {busy_rewrites} row rewrites in 3s window")

            checks.check("idle rewrites no rows", idle_rewrites == 0)
            checks.check("busy streams (rows rewritten)", busy_rewrites > 0)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())