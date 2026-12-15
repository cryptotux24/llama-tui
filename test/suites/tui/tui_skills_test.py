#!/usr/bin/env python3
"""Test for client-side skills.

The chat client extends the server's skills list result with the Claude-
compatible skills found in .claude/skills under the CWD, and answers the
read tool from the CWD first - the server is only asked when the skill
is not present locally. This applies both to tool calls made by the model
and to the interactive /tools <server> <tool> path. The skills tools are
named without the server prefix ("list"/"read" under server "skills"),
so the interactive commands are "/tools skills list" and "/tools skills read".

The mock server scripts one chat turn: list, read(local-one),
read(server-only), final answer. It logs every POST /tools to a
file so the test can verify which calls actually reached the server.
"""
import json
import os
import sys
import tempfile

# Allow running this suite standalone: put the test/ root on sys.path
# so the shared framework modules are importable.
sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30


def main() -> int:
    checks = Checks()
    with tempfile.TemporaryDirectory() as workdir:
        # two Claude-compatible skills in .claude/skills of the CWD
        skills_dir = os.path.join(workdir, ".claude", "skills")
        for name, desc in (("local-one", "Local skill one"),
                           ("local-two", "Local skill two")):
            d = os.path.join(skills_dir, name)
            os.makedirs(d)
            with open(os.path.join(d, "SKILL.md"), "w") as f:
                f.write("---\nname: %s\ndescription: %s\n---\n\n"
                        "# %s\n\n%s BODY\n" % (name, desc, name, desc.upper()))

        log = os.path.join(workdir, "tools.log")
        with Server("skills_server.py", env={"SKILLS_LOG": log}) as url:
            with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS,
                        cwd=workdir) as tui:
                tui.pump(1.0)
                tui.send_line("list the skills")
                tui.pump(4.0)

        text = tui.text

        # list: server list merged with the local skills
        checks.expect_in("list: server part shown",
                         "Server skill alpha", text)
        checks.expect_in("list: local section shown",
                         "Local skills (.claude/skills):", text)
        checks.expect_in("list: first local skill merged",
                         "local-one: Local skill one", text)
        checks.expect_in("list: second local skill merged",
                         "local-two: Local skill two", text)

        # read local-one: answered from disk, content of SKILL.md
        checks.expect_in("read local: content from disk",
                         "LOCAL SKILL ONE BODY", text)

        # read server-only: not local -> fell back to the server
        checks.expect_in("read fallback: server content",
                         "SERVER CONTENT of server-only", text)

        # the scripted turn completed
        checks.expect_in("turn finished", "skills done", text)

        # which tool calls actually reached the server?
        calls = []
        if os.path.exists(log):
            with open(log) as f:
                calls = [json.loads(line) for line in f if line.strip()]
        pairs = [(c["tool"], c["params"].get("name")) for c in calls]
        checks.check("list hit the server",
                     ("list", None) in pairs)
        checks.check("local skill read stayed local (no server call)",
                     ("read", "local-one") not in pairs)
        checks.check("missing skill fell back to the server",
                     ("read", "server-only") in pairs)

        # --- interactive path: /tools <server> <tool> -------------------
        # Second server instance with its own log, so the chat-turn checks
        # above stay independent.
        log2 = os.path.join(workdir, "tools2.log")
        with Server("skills_server.py", env={"SKILLS_LOG": log2}) as url2:
            with TuiApp("llama-tui-dynamic", url=url2, cols=COLS, rows=ROWS,
                        cwd=workdir) as tui2:
                tui2.pump(1.0)
                # list has no parameters -> executes right away
                tui2.send_line("/tools skills list")
                tui2.pump(1.5)
                # read asks for the name; local-one is read from disk
                tui2.send_line("/tools skills read")
                tui2.pump(1.0)
                tui2.send_line("local-one")
                tui2.pump(1.5)
                # server-only is not local -> falls back to the server
                tui2.send_line("/tools skills read")
                tui2.pump(1.0)
                tui2.send_line("server-only")
                tui2.pump(1.5)

        text2 = tui2.text
        checks.expect_in("interactive list: call announced",
                         "Tool call: skills.list {}", text2)
        checks.expect_in("interactive list: server part shown",
                         "Server skill alpha", text2)
        checks.expect_in("interactive list: local section merged",
                         "local-one: Local skill one", text2)
        checks.expect_in("interactive read local: content from disk",
                         "LOCAL SKILL ONE BODY", text2)
        checks.expect_in("interactive read fallback: server content",
                         "SERVER CONTENT of server-only", text2)

        calls2 = []
        if os.path.exists(log2):
            with open(log2) as f:
                calls2 = [json.loads(line) for line in f if line.strip()]
        pairs2 = [(c["tool"], c["params"].get("name")) for c in calls2]
        checks.check("interactive list hit the server",
                     ("list", None) in pairs2)
        checks.check("interactive local skill read stayed local",
                     ("read", "local-one") not in pairs2)
        checks.check("interactive missing skill fell back to the server",
                     ("read", "server-only") in pairs2)
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())