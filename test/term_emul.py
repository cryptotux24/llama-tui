#!/usr/bin/env python3
"""Minimal ANSI screen emulator for testing llama-stats' TUI output.

No external dependencies - it implements just enough of a VT100/xterm to
composite what the TUI writes:

  - CSI sequences: CUP (\\x1b[r;cH), ED (\\x1b[2J), EL (\\x1b[K),
    SGR (\\x1b[...m, ignored), private modes (\\x1b[?...), cursor moves
  - CR, LF, BS
  - deferred wrap (a char written to the last column wraps on the next)

The TUI positions every line with explicit CUP, so LF column semantics
do not affect rendering - which is exactly what the layout tests assert.

Usage:
    screen = Screen(80, 24)
    screen.feed(chunk.decode("utf-8", "replace"))
    print(screen.display)   # list of str rows
"""


class Screen:
    def __init__(self, width=80, height=24):
        self.w = width
        self.h = height
        self.grid = [[" "] * width for _ in range(height)]
        self.row = 0
        self.col = 0
        self._pending_wrap = False
        self._state = "ground"   # ground | esc | csi
        self._csi = ""

    # ---- public ----------------------------------------------------------

    def feed(self, data):
        for ch in data:
            self._feed_char(ch)

    @property
    def display(self):
        return ["".join(row).rstrip() for row in self.grid]

    def find(self, needle):
        """Return (row, col) of the first occurrence of needle, or None."""
        for r, row in enumerate(self.grid):
            line = "".join(row)
            c = line.find(needle)
            if c >= 0:
                return (r, c)
        return None

    def row_text(self, r):
        return "".join(self.grid[r])

    # ---- internals -------------------------------------------------------

    def _feed_char(self, ch):
        if self._state == "esc":
            if ch == "[":
                self._state = "csi"
                self._csi = ""
            else:
                self._state = "ground"  # ignore unknown escapes
            return
        if self._state == "csi":
            if ch.isdigit() or ch == ";" or ch == "?":
                self._csi += ch
                return
            # Final byte: dispatch.
            self._apply_csi(ch, self._csi)
            self._state = "ground"
            self._csi = ""
            return
        # ground
        if ch == "\x1b":
            self._state = "esc"
        elif ch == "\r":
            self._pending_wrap = False
            self.col = 0
        elif ch == "\n":
            self._pending_wrap = False
            self.row = min(self.row + 1, self.h - 1)
        elif ch == "\x08":  # backspace
            self._pending_wrap = False
            self.col = max(0, self.col - 1)
        elif ch == "\t":
            self.col = min(self.w - 1, (self.col // 8 + 1) * 8)
        else:
            self._put(ch)

    def _put(self, ch):
        if self._pending_wrap:
            self._pending_wrap = False
            self.col = 0
            self.row += 1
            if self.row >= self.h:
                self.row = self.h - 1  # clamp (no scrolling needed here)
        if 0 <= self.col < self.w:
            self.grid[self.row][self.col] = ch
            self.col += 1
            if self.col >= self.w:
                self._pending_wrap = True

    def _apply_csi(self, final, params):
        parts = params.split(";")
        nums = []
        for p in parts:
            p = p.lstrip("?")
            try:
                nums.append(int(p) if p else 0)
            except ValueError:
                nums.append(0)

        if final == "m":
            return  # SGR: colors ignored
        if final in ("H", "f"):
            r = nums[0] - 1 if len(nums) > 0 and nums[0] > 0 else 0
            c = nums[1] - 1 if len(nums) > 1 and nums[1] > 0 else 0
            self.row = max(0, min(self.h - 1, r))
            self.col = max(0, min(self.w - 1, c))
            self._pending_wrap = False
        elif final == "J":
            mode = nums[0] if nums else 0
            if mode == 0:  # cursor to end
                for r in range(self.row, self.h):
                    start = self.col if r == self.row else 0
                    for c in range(start, self.w):
                        self.grid[r][c] = " "
            elif mode == 2:  # whole screen
                self.grid = [[" "] * self.w for _ in range(self.h)]
                self.row = self.col = 0
                self._pending_wrap = False
        elif final == "K":
            mode = nums[0] if nums else 0
            if mode == 0:
                for c in range(self.col, self.w):
                    self.grid[self.row][c] = " "
            elif mode == 2:
                self.grid[self.row] = [" "] * self.w
        elif final == "A":
            self.row = max(0, self.row - (nums[0] if nums else 1))
        elif final == "B":
            self.row = min(self.h - 1, self.row + (nums[0] if nums else 1))
        elif final == "C":
            self.col = min(self.w - 1, self.col + (nums[0] if nums else 1))
        elif final == "D":
            self.col = max(0, self.col - (nums[0] if nums else 1))
        # anything else: ignore