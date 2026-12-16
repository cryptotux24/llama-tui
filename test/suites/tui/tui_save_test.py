#!/usr/bin/env python3
"""Tests the /save command: the chat (or parts of it) is exported to
chats/<date>/ in the working directory.

Phase 1 (mock server): /save (whole chat), /save X (last X messages), the
argument validation and the "Nothing to save" case on an empty chat.
Phase 2 (code server): /save X code (the last X code blocks of the chat).
"""
import glob
import os
import re
import sys
import tempfile

# Allow running this suite standalone: put the test/ root on sys.path
# so the shared framework modules are importable.
sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30

SAVED_RE = re.compile(r"Saved (chats/\S+\.md)")


def last_saved(tmp, screen):
    """The file of the most recent /save (the screen keeps older ones)."""
    matches = SAVED_RE.findall(screen)
    if not matches:
        return None
    return os.path.join(tmp, matches[-1])


def saved_files(tmp):
    """All files under <tmp>/chats/, sorted by mtime (oldest first)."""
    files = glob.glob(os.path.join(tmp, "chats", "*", "*.md"))
    return sorted(files, key=os.path.getmtime)


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def main() -> int:
    checks = Checks()

    # --------------------------------------- phase 1: message export
    with tempfile.TemporaryDirectory() as tmp:
        with Server("mock_server.py") as url:
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                        cwd=tmp) as tui:
                tui.pump(1.0)  # startup + connect

                # empty chat -> nothing to save
                tui.send_line("/save")
                tui.pump(0.4)
                checks.expect_in("empty chat: nothing to save",
                                 "Nothing to save", tui.screen_text())

                # argument validation
                tui.send_line("/save 0")
                tui.pump(0.4)
                tui.send_line("/save abc")
                tui.pump(0.4)
                checks.expect_in("bad argument: usage shown",
                                 "Usage: /save | /save X | /save X code",
                                 tui.screen_text())

                # two chat turns; each one is user + tool call + tool result
                # + final answer = 4 messages, so 8 after two turns
                tui.send_line("hello")
                tui.pump(2.0)
                tui.send_line("second")
                tui.pump(2.0)

                # /save: the whole chat
                tui.send_line("/save")
                tui.pump(0.5)
                screen = tui.screen_text()
                checks.expect_in("/save: confirmation shown",
                                 "(8 messages)", screen)
                full_path = last_saved(tmp, screen)
                checks.check("/save: file path reported", full_path is not None)
                if not full_path:
                    return checks.summary()
                full = read(full_path)
                checks.check("/save: under chats/<date>/",
                             os.path.basename(os.path.dirname(full_path)) != "")
                checks.expect_in("/save: user message exported",
                                 "## user", full)
                checks.expect_in("/save: assistant message exported",
                                 "## assistant", full)
                checks.expect_in("/save: tool call exported",
                                 "**tool call:** get_time", full)
                checks.expect_in("/save: tool result exported",
                                 "## tool", full)
                checks.check("/save: no system message exported",
                             "## system" not in full)

                # /save 1: only the last message
                tui.send_line("/save 1")
                tui.pump(0.5)
                one_path = last_saved(tmp, tui.screen_text())
                checks.check("/save 1: file path reported", one_path is not None)
                if one_path:
                    one = read(one_path)
                    checks.check("/save 1: exactly one message",
                                 one.count("## ") == 1)
                    checks.expect_in("/save 1: it is the last (assistant) message",
                                     "## assistant", one)

                # /save 2: the last two messages
                tui.send_line("/save 2")
                tui.pump(0.5)
                two_path = last_saved(tmp, tui.screen_text())
                checks.check("/save 2: file path reported", two_path is not None)
                if two_path:
                    two = read(two_path)
                    checks.check("/save 2: exactly two messages",
                                 two.count("## ") == 2)
                    checks.expect_in("/save 2: truncation noted",
                                     "(last 2 of 8 messages)", two)

                # /save 100: more than available -> all messages
                tui.send_line("/save 100")
                tui.pump(0.5)
                files = saved_files(tmp)
                checks.expect_in("/save 100: clamped to the whole chat",
                                 "(8 messages)", tui.screen_text())
                if files:
                    hundred = read(files[-1])
                    checks.check("/save 100: whole chat in the file",
                                 hundred.count("## ") == 8)
                    checks.expect_not_in("/save 100: no truncation note",
                                         "(last", hundred)

                # no code blocks in this chat
                tui.send_line("/save 1 code")
                tui.pump(0.5)
                checks.expect_in("code mode without blocks: message shown",
                                 "No code blocks found", tui.screen_text())

    # --------------------------------------- phase 2: code block export
    with tempfile.TemporaryDirectory() as tmp:
        with Server("code_server.py") as url:
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                        cwd=tmp) as tui:
                tui.pump(1.0)  # startup + connect
                tui.send_line("give me code")
                tui.pump(1.5)  # the answer contains two fenced code blocks

                # /save 1 code: only the last block
                tui.send_line("/save 1 code")
                tui.pump(0.5)
                screen = tui.screen_text()
                checks.expect_in("/save 1 code: confirmation shown",
                                 "(1 code block)", screen)
                one_path = last_saved(tmp, screen)
                checks.check("/save 1 code: file path reported", one_path is not None)
                if one_path:
                    one = read(one_path)
                    checks.expect_in("/save 1 code: last block saved",
                                     "echo hi", one)
                    checks.expect_not_in("/save 1 code: earlier block skipped",
                                         "print('hello')", one)

                # /save 99 code: more than available -> all blocks
                tui.send_line("/save 99 code")
                tui.pump(0.5)
                all_path = last_saved(tmp, tui.screen_text())
                checks.check("/save 99 code: file path reported", all_path is not None)
                if all_path:
                    allb = read(all_path)
                    checks.expect_in("/save 99 code: first block saved",
                                     "print('hello')", allb)
                    checks.expect_in("/save 99 code: second block saved",
                                     "echo hi", allb)
                    checks.expect_not_in("/save 99 code: nothing dropped, no note",
                                         "(last", allb)

                # /save code without X: all code blocks
                tui.send_line("/save code")
                tui.pump(0.4)
                checks.expect_in("/save code: all blocks saved",
                                 "(2 code blocks)", tui.screen_text())

    # --------------------------------------- the folder is named by date
    with tempfile.TemporaryDirectory() as tmp:
        with Server("mock_server.py") as url:
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                        cwd=tmp) as tui:
                tui.pump(1.0)
                tui.send_line("hello")
                tui.pump(2.0)
                tui.send_line("/save")
                tui.pump(0.5)
                files = saved_files(tmp)
                checks.check("chats/ folder created in the cwd", len(files) == 1)
                if files:
                    folder = os.path.basename(os.path.dirname(files[0]))
                    import datetime
                    today = datetime.date.today().isoformat()
                    checks.check(f"folder is named by date ({today})",
                                 folder == today)

    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())