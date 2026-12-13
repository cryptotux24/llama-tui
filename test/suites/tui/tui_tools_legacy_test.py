#!/usr/bin/env python3
"""Regression test: MCP servers must be listed even when the server's
GET /tools has NO "mcp_server" field (older llama.cpp builds). Such tools
are only marked "type": "mcp" and named "<server>_<tool>"; llama-tui must
derive the server from the name prefix instead of dumping everything into
"built-in". Also checks that /tools <server> <tool> accepts the bare tool
name behind the prefix (e.g. "goto" for "lightpanda_goto").
"""
import sys

import os

# Allow running this suite standalone: put the test/ root on sys.path
# so the shared framework modules are importable.
sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp
from tui_screen import screen_lines

COLS, ROWS = 100, 40


def main() -> int:
    checks = Checks()
    with Server("legacy_tools_server.py") as url:
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS) as tui:
            tui.pump(1.0)
            tui.send_line("/tools")            # -> built-in + MCP servers derived from names
            tui.pump(1.2)
            top_mark = tui.mark()
            tui.send_line("/tools lightpanda")  # -> tools of the derived "lightpanda" server
            tui.pump(1.2)
            tui.send_line("/tools lightpanda search")  # bare name, no params -> runs at once
            tui.pump(1.2)
            tui.send_line("/tools lightpanda goto")    # bare name behind the prefix
            tui.pump(1.2)
            tui.send_line("http://example.com")        # value for the required url param
            tui.pump(1.2)
            tui.send_line("/tools lightpanda lightpanda_search")  # full ID still works
            tui.pump(1.2)

        clean = tui.screen_text()
        top_clean = "\n".join(screen_lines(tui.text_upto(top_mark), ROWS, COLS))

        checks.expect_in("servers derived from names", "MCP servers (4):", top_clean)
        checks.expect_in("ccc listed", "ccc (1 tool)", top_clean)
        checks.expect_in("skills listed", "skills (1 tool)", top_clean)
        checks.expect_in("llms listed", "llms (1 tool)", top_clean)
        checks.expect_in("lightpanda listed", "lightpanda (2 tools)", top_clean)
        checks.expect_in("built-in listed separately", "built-in (2 tools):", top_clean)
        checks.check("built-in before MCP servers",
                     top_clean.find("built-in") < top_clean.find("MCP servers"))
        checks.expect_not_in("mcp tools not in built-in",
                             "ccc_search_talks [server]", top_clean)
        checks.expect_in("drill-down lists server tools", "lightpanda_goto [mcp]", clean)
        # the bare name "goto" resolves to lightpanda_goto; the call line always
        # shows the full tool ID that is POSTed
        checks.expect_in("bare tool name accepted",
                         "Tool call: lightpanda.lightpanda_goto", clean)
        checks.expect_in("param prompt shown",
                         "Call tool lightpanda.lightpanda_goto", clean)
        checks.expect_in("param value used", 'url = "http://example.com"', clean)
        checks.expect_in("full tool ID accepted",
                         "Tool call: lightpanda.lightpanda_search", clean)
        checks.expect_in("results shown", "ok: lightpanda_search", clean)
        checks.expect_in("results shown", "ok: lightpanda_goto", clean)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())