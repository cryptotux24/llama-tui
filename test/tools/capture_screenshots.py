#!/usr/bin/env python3
"""Generate the README screenshots (docs/screenshots/*.png).

Each scenario runs llama-tui in a pty, types the commands (/tools, /set,
/run, /queue, /help, ...), replays the captured ANSI stream into a coloured
cell grid and renders it as a PNG terminal window.

By default every scenario starts a mock llama-server (test/mocks/). With
``--live`` the real llama-server from LLAMA_LIVE_URL (default
http://llama:8080) is used instead - the screenshots then show real model
output, real tool calls and real performance stats.

Usage:
    python3 test/tools/capture_screenshots.py [--live] [outdir]

Needs Pillow (`pip install pillow`); the DejaVu Sans Mono fonts are bundled
in test/tools/fonts/ (they cover box drawing and braille spinner glyphs).
"""
import argparse
import os
import re
import sys
import tempfile

# Project root (two levels up from test/tools/) and the test/ dir so the
# shared framework modules are importable.
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
os.chdir(ROOT)
sys.path.insert(0, os.path.join(ROOT, "test"))

from framework import Server, TuiApp, live_url  # noqa: E402

from PIL import Image, ImageDraw, ImageFont  # noqa: E402

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("outdir", nargs="?",
                    default=os.path.join(ROOT, "docs", "screenshots"))
parser.add_argument("--live", action="store_true",
                    help="use the real llama-server instead of the mocks")
ARGS = parser.parse_args()
OUTDIR = ARGS.outdir
LIVE_URL = live_url() if ARGS.live else None
if ARGS.live and not LIVE_URL:
    sys.exit("no live llama-server reachable (LLAMA_LIVE_URL?) - "
             "run without --live to use the mock servers")

COLS, ROWS = 100, 28
FONT = os.path.join(ROOT, "test", "tools", "fonts", "DejaVuSansMono.ttf")
FONT_BOLD = os.path.join(ROOT, "test", "tools", "fonts", "DejaVuSansMono-Bold.ttf")

# ---------------------------------------------------------------- terminal
# colours (One Half Dark-ish, matching the project's dark theme)

BG = "#1e2127"
FG_DEFAULT = "#abb2bf"
DIM = "#5c6370"
FG_MAP = {
    30: "#5c6370", 31: "#e06c75", 32: "#98c379", 33: "#e5c07b",
    34: "#61afef", 35: "#c678dd", 36: "#56b6c2", 37: "#abb2bf",
    90: "#5c6370", 91: "#e06c75", 92: "#98c379", 93: "#e5c07b",
    94: "#61afef", 95: "#c678dd", 96: "#56b6c2", 97: "#ffffff",
}

CSI_RE = re.compile(r"\x1b\[([\?0-9;]*)([@-~])")


def replay(data, rows, cols):
    """Replay an ANSI stream into a grid of (char, style) cells.

    Like tui_screen.screen_lines(), but keeps the SGR state per cell so the
    screenshot can be rendered with colours. Handles exactly the sequences
    llama-tui emits: CUP, EL/ED, SGR, CR/LF/BS and plain text.
    """
    grid = [[[" ", None] for _ in range(cols)] for _ in range(rows)]
    cr, cc = 0, 0
    st = {"fg": None, "bold": False, "dim": False, "rev": False}

    def put(ch):
        nonlocal cc
        if 0 <= cr < rows and 0 <= cc < cols:
            grid[cr][cc] = [ch, dict(st)]
        cc += 1
        if cc >= cols:
            cc = cols - 1

    i, n = 0, len(data)
    while i < n:
        ch = data[i]
        if ch == "\x1b":
            m = CSI_RE.match(data, i)
            if not m:
                i += 1
                continue
            params, final = m.group(1), m.group(2)
            if "?" not in params:  # private modes: ignore
                nums = [int(p) if p else 0 for p in params.split(";")] if params else []
                if final in "Hf":
                    cr = (nums[0] - 1) if nums and nums[0] > 0 else 0
                    cc = (nums[1] - 1) if len(nums) > 1 and nums[1] > 0 else 0
                elif final == "J":
                    mode = nums[0] if nums else 0
                    if mode == 2:
                        grid = [[[" ", None] for _ in range(cols)] for _ in range(rows)]
                    elif mode == 0:
                        for r in range(cr, rows):
                            for c in range(cc if r == cr else 0, cols):
                                grid[r][c] = [" ", None]
                elif final == "K":
                    mode = nums[0] if nums else 0
                    for c in range(cols):
                        if mode == 2 or (mode == 0 and c >= cc):
                            grid[cr][c] = [" ", None]
                elif final == "m":
                    k = 0
                    while k < len(nums):
                        v = nums[k]
                        if v == 0:
                            st.update(fg=None, bold=False, dim=False, rev=False)
                        elif v == 1:
                            st["bold"] = True
                        elif v == 2:
                            st["dim"] = True
                        elif v == 22:
                            st["bold"] = st["dim"] = False
                        elif v == 7:
                            st["rev"] = True
                        elif v == 27:
                            st["rev"] = False
                        elif v == 39:
                            st["fg"] = None
                        elif v in FG_MAP:
                            st["fg"] = v
                        elif v == 38 and k + 2 < len(nums) and nums[k + 1] == 5:
                            st["fg"] = None  # 256-colour: not used, ignore
                            k += 2
                        k += 1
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
    return grid


def _hex(c):
    return tuple(int(c[i:i + 2], 16) for i in (1, 3, 5))


def render_png(grid, title, path):
    """Render a cell grid as a PNG terminal window."""
    font = ImageFont.truetype(FONT, 15)
    bold_font = ImageFont.truetype(FONT_BOLD, 15)
    cw = font.getlength("M")
    rowh = 21
    pad, title_h = 16, 34
    rows, cols = len(grid), len(grid[0])
    w = int(cols * cw) + 2 * pad
    h = rows * rowh + title_h + 2 * pad
    img = Image.new("RGB", (w, h), "#16181d")
    d = ImageDraw.Draw(img)

    # window body + title bar
    d.rounded_rectangle([0, 0, w - 1, h - 1], radius=10, fill=BG)
    d.rounded_rectangle([0, 0, w - 1, title_h + 6], radius=10, fill="#181a20")
    d.rectangle([0, title_h - 4, w - 1, title_h + 6], fill="#181a20")
    for k, dot in enumerate(["#ff5f56", "#ffbd2e", "#27c93f"]):
        d.ellipse([14 + k * 20, 12, 26 + k * 20, 24], fill=dot)
    tw = d.textlength(title, font=font)
    d.text(((w - tw) / 2, 9), title, font=font, fill="#76787e")

    y0 = title_h + pad - 4
    for r, row in enumerate(grid):
        y = y0 + r * rowh
        for c, (ch, st) in enumerate(row):
            if ch == " ":
                continue
            fg, bg = FG_DEFAULT, None
            if st:
                if st["fg"] is not None:
                    fg = FG_MAP[st["fg"]]
                if st["dim"]:
                    fg = DIM
                if st["rev"]:
                    fg, bg = bg or BG, fg
            f = bold_font if (st and st["bold"]) else font
            d.text((pad + c * cw, y), ch, font=f, fill=fg)
    img.save(path)


# ---------------------------------------------------------------- scenarios
# Each scenario gets a fresh TuiApp connected to its mock server and types
# the commands; afterwards the full output stream is replayed + rendered.

def sc_chat(tui):
    """Chat turn: tool call, streamed answer, performance stats."""
    tui.pump(1.0)
    if LIVE_URL:
        # Real model: one tool-call round (read_file), then the answer.
        # The path is relative to the server's cwd, hence the llama-tui/
        # prefix; the line range keeps the tool result display compact.
        tui.send_line("Use the read_file tool to read lines 1 to 5 of "
                      "llama-tui/README.md (path llama-tui/README.md, "
                      "start_line 1, end_line 5), then tell me what the "
                      "first lines say.")
        tui.wait_for("last:", timeout=90)  # turn summary appears when done
        tui.pump(0.5)
    else:
        tui.send_line("What time is it?")
        tui.pump(5.0)


def sc_tools(tui):
    """/tools: built-in tools + MCP servers with tool counts."""
    tui.pump(1.0)
    tui.send_line("/tools")
    tui.wait_for("MCP servers", timeout=10)
    tui.pump(0.5)


def sc_tool_call(tui):
    """/tools <server> <tool>: parameter prompts, then the result."""
    tui.pump(1.0)
    if LIVE_URL:
        # Built-in tool: required param (path) + optional ones. The line
        # range keeps the result compact (the whole README would overflow
        # the screen with its 4000-char result dump).
        tui.send_line("/tools built-in read_file")
        tui.wait_for("path (string, required)", timeout=10)
        tui.send_line("llama-tui/README.md")  # relative to the server's cwd
        tui.pump(0.4)
        tui.send_line("1")   # start_line
        tui.pump(0.4)
        tui.send_line("3")   # end_line
        tui.pump(0.4)
        tui.send("\n")       # append_loc: skipped -> call executes
        tui.wait_for("<-", timeout=30)
        tui.pump(0.5)
    else:
        tui.send_line("/tools lightpanda lightpanda_goto")
        tui.pump(1.0)
        tui.send_line("http://example.com")
        tui.pump(0.6)
        tui.send("\n")  # empty -> optional param skipped
        tui.pump(1.2)


def sc_set(tui):
    """/set NAME=value overrides + the settings listing."""
    tui.pump(1.0)
    tui.send_line("/set MAX_TOOL_ROUNDS=123")
    tui.pump(0.5)
    tui.send_line("/set LLAMA_TUI_HTTP_TIMEOUT=30")
    tui.pump(0.5)
    tui.send_line("/set")
    tui.wait_for("Settings (", timeout=10)
    tui.pump(0.4)


def sc_queue(tui):
    """/run queues prompts; /queue lists the waiting ones."""
    tui.pump(1.0)
    tui.send_line("/run alpha")
    tui.pump(0.2)
    tui.send_line("/run beta")
    tui.pump(0.2)
    tui.send_line("/run gamma")
    tui.pump(0.3)
    tui.send_line("/queue")
    tui.wait_for("Queued prompts:", timeout=10)
    tui.pump(0.4)
    # With the live server we capture while the worker is still busy with
    # the first prompt - the screen then shows the queue echoes, the /queue
    # listing and the activity spinner at once. (Waiting for all turns to
    # finish would scroll the queue list off the screen.)


def sc_help(tui):
    """/help: the key/command overlay."""
    tui.pump(1.0)
    tui.send_line("/help")
    tui.pump(0.8)


def sc_save(tui):
    """/save: export the chat to chats/<date>/."""
    tui.pump(1.0)
    if LIVE_URL:
        tui.send_line("Say hello in one short sentence.")
        tui.wait_for("last:", timeout=90)
        tui.pump(0.3)
    else:
        tui.send_line("hello")
        tui.pump(4.0)
    tui.send_line("/save")
    tui.wait_for("Saved ", timeout=10)
    tui.pump(0.4)


# (name, title, mock script, scenario fn, cwd: None | "tmp")
SCENARIOS = [
    ("chat", "llama-tui — chat", "mock_server.py", sc_chat, None),
    ("tools", "llama-tui — /tools", "toolcall_server.py", sc_tools, None),
    ("tool-call", "llama-tui — direct tool call", "toolcall_server.py", sc_tool_call, None),
    ("set", "llama-tui — /set", "mock_server.py", sc_set, None),
    ("queue", "llama-tui — /run + /queue", "queue_server.py", sc_queue, None),
    ("help", "llama-tui — /help", "mock_server.py", sc_help, None),
    ("save", "llama-tui — /save", "mock_server.py", sc_save, "tmp"),
]


def main():
    os.makedirs(OUTDIR, exist_ok=True)
    for name, title, mock, fn, cwd in SCENARIOS:
        tmp = tempfile.TemporaryDirectory() if cwd == "tmp" else None
        if LIVE_URL:
            tui = TuiApp("llama-tui-dynamic", url=LIVE_URL, cols=COLS, rows=ROWS,
                         cwd=tmp.name if tmp else None)
            with tui:
                fn(tui)
                grid = replay(tui.text, ROWS, COLS)
        else:
            with Server(mock) as url:
                with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                            cwd=tmp.name if tmp else None) as tui:
                    fn(tui)
                    grid = replay(tui.text, ROWS, COLS)
        out = os.path.join(OUTDIR, name + ".png")
        render_png(grid, title, out)
        print(f"wrote {out}")
        if tmp:
            tmp.cleanup()


if __name__ == "__main__":
    main()