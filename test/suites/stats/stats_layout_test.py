#!/usr/bin/env python3
"""TUI layout tests: drive the real binary in a pty and composite what a
terminal would show, using the dependency-free emulator in term_emul.py.

These tests assert what the *user sees*: no wrapped lines, sections in
place, the busy summary, and a properly centered, non-bleeding help box.

Run via `make test` or directly: python3 test/tui_layout_test.py
"""
import sys
import time

import os

# Allow running this suite standalone: put the test/ root on sys.path
# so the shared framework modules are importable.
sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp
from term_emul import Screen


def run_tui(width: int, height: int,
            env_extra=None, script=None, total: float = 4.0) -> Screen:
    """Run the llama-stats TUI against a fresh mock; composite what a
    terminal would show and return it.

    ``script`` is a list of (seconds_offset, key) to send at that time.
    """
    with Server("stats_mock_server.py", env=env_extra or {}) as url:
        with TuiApp("llama-stats", args=[url], cols=width, rows=height,
                    quit_seq="q") as tui:
            script = list(script or [])
            start = time.time()
            while time.time() - start < total:
                elapsed = time.time() - start
                while script and script[0][0] <= elapsed:
                    _, key = script.pop(0)
                    tui.send(key)
                tui.pump(0.1)
            text = tui.text  # capture before close()
    screen = Screen(width, height)
    screen.feed(text)
    return screen


def main() -> int:
    checks = Checks()
    print("== TUI layout tests ==")

    # ---- 1. frame structure at 80 cols -----------------------------------
    s = run_tui(80, 24, total=3.0)
    rows = s.display
    checks.check("header on row 0", rows[0].startswith(" llama-stats"))
    checks.check("rule under header",
                 set(rows[1].strip()) == {"─"} and len(rows[1].strip()) == 80)
    checks.check("SERVER section", s.find("─ SERVER ") is not None)
    checks.check("LIVE section", s.find("─ LIVE ") is not None)
    checks.check("SLOTS section", s.find("─ SLOTS ") is not None)
    checks.check("footer hints", s.find("q quit") is not None)
    checks.check("no blank line between sections",
                 all(rows[i].strip() != "" for i in range(len(rows))
                     if "─ SERVER" in rows[i] or "─ LIVE" in rows[i]
                     or "─ SLOTS" in rows[i]))

    # ---- 2. busy summary in header ---------------------------------------
    s = run_tui(80, 24, env_extra={"MOCK_BUSY_SLOTS": "2"}, total=3.0)
    checks.expect_in("header shows 2/2 busy", "2/2 busy", s.display[0])

    # ---- 3. no wrapping with an over-long URL ----------------------------
    # A URL longer than the terminal must not wrap: the header splits onto
    # two lines, every line is clamped to the width, and the sections stay
    # intact below.
    with Server("stats_mock_server.py") as base_url:
        long_url = base_url + "/" + "x" * 200
        with TuiApp("llama-stats", args=[long_url], cols=45, rows=24,
                    quit_seq="q") as tui:
            tui.pump(3.0)
            text = tui.text
    screen = Screen(45, 24)
    screen.feed(text)
    rows = screen.display
    # Full-width rules exist and are intact - a wrapped line would shift
    # them or break them.
    rule_rows = [i for i, r in enumerate(rows)
                 if r.strip() and set(r.strip()) == {"─"} and len(r.strip()) == 45]
    checks.check("long URL: intact rules present", len(rule_rows) >= 2)
    checks.check("long URL: server reachable", any("● OK" in r for r in rows[:3]))
    checks.check("long URL: sections rendered", any("─ SERVER " in r for r in rows))

    # ---- 4. help overlay: centered, bordered, no bleed -------------------
    s = run_tui(80, 24, script=[(2.0, "h")], total=3.5)
    top = s.find("┌─ llama-stats keys")
    checks.check("help box shown", top is not None)
    if top is not None:
        tr, tc = top
        bot = s.find("└─")
        checks.check("help box bottom border", bot is not None and bot[1] == tc)
        interior_ok = True
        for r in range(tr + 1, bot[0]):
            if s.row_text(r)[tc] != "│":
                interior_ok = False
        checks.check("help box side borders aligned", interior_ok)
        top_row = s.row_text(tr)
        checks.check("help box top-right corner",
                     "┐" in top_row and top_row.index("┐") > tc)
        # no stats bleed: outside the box, the covered rows are blank
        bw = top_row.index("┐") - tc + 1
        bleed = False
        for r in range(tr, bot[0] + 1):
            row = s.row_text(r)
            if row[:tc].strip() or row[tc + bw:].strip():
                bleed = True
        checks.check("no stats bleed around box", not bleed)
        checks.expect_in("help lists keys", "q, Ctrl-C", "\n".join(s.display))

    # ---- 5. Esc closes the help ------------------------------------------
    s = run_tui(80, 24, script=[(2.0, "h"), (3.0, "\x1b")], total=4.0)
    checks.check("Esc closes help", s.find("┌─ llama-stats keys") is None)
    checks.check("stats visible after Esc", s.find("─ SERVER ") is not None)

    # ---- 6. help box on a narrow terminal --------------------------------
    s = run_tui(45, 24, script=[(2.0, "h")], total=3.5)
    top = s.find("┌─ llama-stats keys")
    checks.check("narrow: help box shown", top is not None)
    if top is not None:
        tr, tc = top
        bot = s.find("└─")
        checks.check("narrow: borders aligned", bot is not None and bot[1] == tc)
        checks.check("narrow: box fits width",
                     tc + (s.row_text(tr).index("┐") - tc + 1) <= 45)

    # ---- 7. short terminal drops optional lines --------------------------
    s_full = run_tui(80, 24, total=3.0)
    s_short = run_tui(80, 14, total=3.0)
    full_text = "\n".join(s_full.display)
    short_text = "\n".join(s_short.display)
    checks.expect_in("tall: totals line present", "totals", full_text)
    checks.expect_not_in("short: totals line dropped", "totals", short_text)
    checks.check("short: frame fits height",
                 all(s_short.row_text(r).strip() != "" or r >= 14 for r in range(14)))
    checks.expect_in("short: slots still shown", "─ SLOTS ", short_text)

    # ---- 8. idle slot shows no live rate ---------------------------------
    s = run_tui(80, 24, env_extra={"MOCK_BUSY_SLOTS": "1"}, total=4.0)
    busy_row = next((l for l in s.display if "● busy" in l), "")
    idle_row = next((l for l in s.display if "○ idle" in l), "")
    checks.expect_in("busy slot shows live rate", "tok/s", busy_row)
    checks.check("idle slot shows no live rate", idle_row.rstrip().endswith("-"))

    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())