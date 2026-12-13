#!/usr/bin/env python3
"""Minimal terminal-screen emulator for the TUI tests.

Replays a captured output stream and returns the final screen as a list of
lines (trailing spaces stripped). This makes the tests independent of how
the TUI emits frames: whether it redraws the whole screen every frame or
only the rows that changed (diff rendering), the reconstructed screen is
the same.

Only the sequences llama-tui actually emits are handled: cursor positioning
(CUP), erase in line / in display (EL/ED), SGR and private modes (ignored),
plus CR/LF/BS and plain text.
"""
import re

CSI_RE = re.compile(r"\x1b\[([\?0-9;]*)([@-~])")


def screen_lines(data, rows, cols):
    screen = [[" "] * cols for _ in range(rows)]
    cr, cc = 0, 0

    def put(ch):
        nonlocal cc
        if 0 <= cr < rows and 0 <= cc < cols:
            screen[cr][cc] = ch
        cc += 1
        if cc >= cols:
            cc = cols - 1  # no wrap-around needed for these tests

    i, n = 0, len(data)
    while i < n:
        ch = data[i]
        if ch == "\x1b":
            m = CSI_RE.match(data, i)
            if not m:
                i += 1  # lone ESC or incomplete sequence
                continue
            params, final = m.group(1), m.group(2)
            if "?" not in params:  # private modes (cursor, bracketed paste, alt screen): ignore
                nums = [int(p) if p else 0 for p in params.split(";")] if params else []
                if final in "Hf":  # cursor position
                    cr = (nums[0] - 1) if len(nums) > 0 and nums[0] > 0 else 0
                    cc = (nums[1] - 1) if len(nums) > 1 and nums[1] > 0 else 0
                elif final == "J":  # erase in display
                    mode = nums[0] if nums else 0
                    if mode == 2:
                        screen = [[" "] * cols for _ in range(rows)]
                    elif mode == 0:
                        for r in range(cr, rows):
                            start = cc if r == cr else 0
                            for c in range(start, cols):
                                screen[r][c] = " "
                    # mode 1 (up) / 3 (scrollback): not emitted, ignore
                elif final == "K":  # erase in line
                    mode = nums[0] if nums else 0
                    if mode == 2:
                        for c in range(cols):
                            screen[cr][c] = " "
                    elif mode == 0:
                        for c in range(cc, cols):
                            screen[cr][c] = " "
                # 'm' (SGR) and everything else: ignore
            i = m.end()
            continue
        if ch == "\r":
            cc = 0
        elif ch == "\n":
            cr = min(cr + 1, rows - 1)
        elif ch == "\b":
            cc = max(cc - 1, 0)
        elif ch >= " ":
            put(ch)
        i += 1
    return ["".join(row).rstrip() for row in screen]