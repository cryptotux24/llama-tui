#!/usr/bin/env python3
"""Smoke test against a REAL llama-server, when one is reachable.

Unlike the mock-based suites this exercises the actual server: connection,
/props and one full chat turn (streamed, with usage stats). It is skipped
when no live server is reachable, so `make test` stays green without one.

The live URL defaults to http://llama:8080 and can be overridden with the
LLAMA_LIVE_URL environment variable.
"""
# Allow running this suite standalone: put the test/ root on sys.path
# so the shared framework modules are importable.
import os
import sys

sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, TuiApp, live_url

COLS, ROWS = 100, 30
RESPONSE_TIMEOUT = 60.0  # a real model can be slow; be generous


def main() -> int:
    url = live_url()
    if url is None:
        print(f"SKIP: no live llama-server reachable "
              f"(tried {os.environ.get('LLAMA_LIVE_URL', 'http://llama:8080')})")
        return 0

    checks = Checks()
    print(f"live server: {url}")
    with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS) as tui:
        # The TUI connects on startup.
        checks.check("connected to live server",
                     tui.wait_for("Connected", timeout=15.0))

        # /props must return model info from the real server.
        tui.send_line("/props")
        checks.check("/props returns model info",
                     tui.wait_for("Model:", timeout=10.0)
                     or tui.wait_for("model", timeout=5.0))

        # One full chat turn: send a prompt and wait for the turn to finish.
        # The TUI prints "last: N tok ..." turn stats once the stream ended.
        tui.send_line("Reply with the single word: pong")
        checks.check("chat turn completes against live server",
                     tui.wait_for("last:", timeout=RESPONSE_TIMEOUT))

    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())