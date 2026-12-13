#!/usr/bin/env python3
"""Tests the new features: /connect <url>, activity spinner, live perf stats,
engine perf stats, and the scrollback buffer."""
import sys

import os

# Allow running this suite standalone: put the test/ root on sys.path
# so the shared framework modules are importable.
sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30
SPINNER = "\u280b\u2819\u2839\u2838\u283c\u2834\u2826\u2827"


def main() -> int:
    checks = Checks()
    with Server("mock_server.py") as mock_url, \
            Server("stress_server.py", 1500, 4) as stress_url:
        with TuiApp("llama-tui-dynamic", url=mock_url, cols=COLS, rows=ROWS) as tui:
            tui.pump(1.0)  # startup + connect to mock

            # --- activity spinner while the LLM is working (tool-call flow)
            mark = tui.mark()
            tui.send_line("hello")
            tui.pump(2.0)
            t = tui.text_since(mark)
            checks.check("Activity spinner while working",
                         any(c in t for c in SPINNER))
            checks.check("'working' state in status bar", "working" in t)

            # --- turn stats when idle (derived from the OpenAI stream: usage
            # counters and timings; the mock has no /metrics endpoint at all).
            # The TUI uses diff rendering, so check the reconstructed screen.
            tui.pump(2.5)
            engine_screen = tui.screen_text()
            checks.check("Turn stats when idle (stream-derived)",
                         "last:" in engine_screen and "t/s" in engine_screen
                         and "prompt 24" in engine_screen)

            # --- /connect <url> to the stress server
            mark = tui.mark()
            tui.send_line(f"/connect {stress_url}")
            tui.pump(1.5)
            checks.expect_in("/connect <url>", f"Connected: {stress_url}",
                             tui.text_since(mark))

            # --- /connect with a bare host:port (scheme added automatically)
            mark = tui.mark()
            tui.send_line("/connect 127.0.0.1:" + mock_url.rsplit(":", 1)[1])
            tui.pump(1.5)
            checks.expect_in("/connect bare host:port", f"Connected: {mock_url}",
                             tui.text_since(mark))

            # --- /connect with an invalid URL
            mark = tui.mark()
            tui.send_line("/connect ftp://nope")
            tui.pump(0.8)
            checks.expect_in("/connect invalid URL rejected", "Invalid URL",
                             tui.text_since(mark))

            # --- live perf stats while the stress server streams
            tui.send_line(f"/connect {stress_url}")
            tui.pump(1.5)
            mark = tui.mark()
            tui.send_line("go")
            tui.pump(3.0)
            t = tui.text_since(mark)
            checks.check("Live t/s while generating",
                         "live:" in t and "t/s" in t and "tok)" in t)
            checks.check("Spinner during long stream",
                         any(c in t for c in SPINNER))
            tui.pump(5.0)  # wait for the stream to finish

            # --- scrollback: many messages, then PGUP reveals older ones
            tui.send_line(f"/connect {mock_url}")
            tui.pump(1.5)
            for i in range(8):
                tui.send_line(f"msg{i}")
                tui.pump(1.3)
            mark = tui.mark()  # only look at what appears after scrolling
            tui.send("\x1b[5~")  # PGUP
            tui.pump(0.6)
            t_after = tui.text_since(mark)
            checks.check("Scrollback: PGUP shows older messages",
                         "msg0" in t_after or "msg1" in t_after)
            tui.send("\x1b[6~")  # PGDN
            tui.pump(0.4)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())