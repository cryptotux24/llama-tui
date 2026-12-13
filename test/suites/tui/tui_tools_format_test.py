#!/usr/bin/env python3
"""Regression test for the /tools drill-down and its formatting.

/tools            lists the built-in tools first (the tools llama-server
                  offers without an MCP server), then the MCP servers with
                  their tool counts.
/tools <server>   lists the tools of that MCP server.

Formatting of the tool entries: long descriptions must be cut to at most 2
lines and ellipsised, short ones shown in full, and tools without a
description must not show a dangling " - ".
"""
import re
import sys

import os

# Allow running this suite standalone: put the test/ root on sys.path
# so the shared framework modules are importable.
sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp
from tui_screen import screen_lines

COLS, ROWS = 100, 30
TAIL_PHRASE = "Otherwise needs TYPESAFE_API_KEY"  # end of the long description


def main() -> int:
    checks = Checks()
    with Server("longdesc_server.py") as url:
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS) as tui:
            tui.pump(1.0)
            tui.send_line("/tools")             # -> built-in tools, then MCP servers
            tui.pump(1.2)
            top_mark = tui.mark()               # snapshot of the top-level listing
            tui.send_line("/tools lightpanda")  # -> the MCP server's tools
            tui.pump(1.2)
            tui.send_line("/tools built-in")    # -> the built-in tools
            tui.pump(1.2)

        # Reconstruct the screens from the output stream: works regardless of
        # whether the TUI redraws the whole screen every frame or only rows.
        clean = tui.screen_text()
        top_clean = "\n".join(screen_lines(tui.text_upto(top_mark), ROWS, COLS))

        checks.expect_in("server list header", "MCP servers (1):", clean)
        checks.expect_in("mcp server listed with count", "lightpanda (2 tools)", clean)
        checks.expect_in("built-in tools listed with count", "built-in (2 tools)", clean)
        # Top-level listing: built-in tools first, then the MCP servers.
        checks.expect_in("top level: built-in header", "built-in (2 tools):", top_clean)
        checks.expect_in("top level: built-in tools listed by name",
                         "get_time [server]", top_clean)
        checks.expect_in("top level: built-in tools listed by name",
                         "no_desc [server]", top_clean)
        checks.check("top level: built-in before MCP servers",
                     top_clean.find("built-in") < top_clean.find("MCP servers"))
        checks.expect_in("top level: mcp server listed with count",
                         "lightpanda (2 tools)", top_clean)
        checks.expect_in("mcp tools listed after drill-down",
                         "lightpanda_goto [mcp]", clean)
        checks.expect_in("short description shown in full",
                         "Return the current server time.", clean)
        checks.expect_in("long description ellipsised", "\u2026", clean)
        checks.expect_not_in("long description tail cut off", TAIL_PHRASE, clean)
        checks.check("tool without description has no dangling dash",
                     re.search(r"no_desc \[server\]\s*$", clean, re.M) is not None)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())