#!/usr/bin/env python3
"""Regression test for the live tokens/s display.

reason_server streams a slow reasoning phase (~30 tok/s) then a fast answer
phase (~250 tok/s). The live rate must track the *present* speed, so during
the answer phase it has to climb to near the true rate.

The old implementation showed the average since the first token, which is
dominated by the slow reasoning phase and stays far below the true rate -
this test fails for that behaviour (max rate would be ~140 instead of ~240).
"""
import re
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
    with Server("reason_server.py") as url:
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS) as tui:
            tui.pump(1.0)
            tui.send_line("go")
            tui.pump(7.0)  # reasoning (~2 s) + answer (~2 s) + margin

        text = tui.text
        rates = [float(m.group(1)) for m in re.finditer(r"live: ([\d.]+) t/s", text)]
        max_rate = max(rates) if rates else 0.0
        # During the answer phase the window rate must reach near the true
        # 250 tok/s. The old cumulative average would peak around ~140 here.
        checks.check(f"live rate tracks present speed "
                     f"(max {max_rate:.1f} t/s, need > 200)",
                     max_rate > 200.0)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())