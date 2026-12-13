#!/usr/bin/env python3
"""Test for the reworked /tools command and direct MCP tool calls.

/tools                  -> lists the MCP servers with their tool counts
/tools <server>         -> lists all tools of that MCP server
/tools <server> <tool>  -> calls the tool directly: the client asks for one
                           value per parameter (required params must be
                           filled, empty skips optional ones), then executes
                           via POST /tools. CTRL+C cancels the collection.
"""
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
    with Server("toolcall_server.py") as url:
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS) as tui:
            tui.pump(1.0)

            # --- level 1: MCP servers with tool counts
            tui.send_line("/tools")
            tui.pump(1.0)

            # --- level 2: tools of one MCP server
            tui.send_line("/tools lightpanda")
            tui.pump(1.0)

            # --- level 3a: tool without parameters runs immediately
            tui.send_line("/tools lightpanda get_time")
            tui.pump(1.0)

            # --- level 3b: tool with parameters asks for the values
            tui.send_line("/tools lightpanda lightpanda_goto")
            tui.pump(1.0)
            tui.send("\n")            # empty value for a required param -> re-prompt
            tui.pump(0.6)
            tui.send_line("http://example.com")
            tui.pump(0.6)
            tui.send("\n")            # empty value for an optional param -> skipped
            tui.pump(1.0)

            # --- level 3c: unknown tool
            tui.send_line("/tools lightpanda nope")
            tui.pump(1.0)

            # --- cancel with CTRL+C while collecting values
            tui.send_line("/tools other search")
            tui.pump(1.0)
            tui.send("\x03")
            tui.pump(0.6)

        text = tui.text
        checks.expect_in("level 1: server list header", "MCP servers (2):", text)
        checks.expect_in("level 1: lightpanda with count", "lightpanda (2 tools)", text)
        checks.expect_in("level 1: other with count", "other (1 tool)", text)
        checks.expect_in("level 2: tools of lightpanda", "lightpanda_goto [mcp]", text)
        checks.expect_in("level 3a: immediate call announced",
                         "Tool call: lightpanda.get_time {}", text)
        checks.expect_in("level 3a: result shown", "ok: get_time {}", text)
        checks.expect_in("level 3b: prompt header",
                         "Call tool lightpanda.lightpanda_goto", text)
        checks.expect_in("level 3b: required param asked",
                         "url (string, required): The URL to open", text)
        checks.expect_in("level 3b: empty required re-prompted", "url is required", text)
        checks.expect_in("level 3b: value echoed", 'url = "http://example.com"', text)
        checks.expect_in("level 3b: optional param asked", "wait (boolean, optional)", text)
        checks.expect_in("level 3b: empty optional skipped", "wait = (skipped)", text)
        checks.expect_in("level 3b: call executed with params",
                         'Tool call: lightpanda.lightpanda_goto {"url":"http://example.com"}',
                         text)
        checks.expect_in("level 3b: result shown", "ok: lightpanda_goto", text)
        checks.expect_in("level 3c: unknown tool rejected", "Unknown tool: lightpanda.nope", text)
        checks.expect_in("cancel: CTRL+C cancels collection", "Tool call cancelled.", text)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())