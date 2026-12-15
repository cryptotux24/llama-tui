#!/usr/bin/env python3
"""Tests project context loading: CLAUDE.md and AGENTS.md in the working
directory are injected as a leading system message (one local "Loaded ..."
line per file, never sent to the model), LLAMA_TUI_CONTEXT_FILE overrides the
lookup (and /dev/null disables it), and /clear keeps the context."""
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


def captured_requests(capture_path):
    reqs = []
    if os.path.exists(capture_path):
        with open(capture_path, encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if line:
                    reqs.append(json.loads(line))
    return reqs


def system_messages(msgs):
    return [m for m in msgs if m.get("role") == "system"]


def scenario(checks, name, files, env=None, prompt="hello",
             expect_loaded=(), expect_not_loaded=(),
             expect_system=None, expect_no_system=False, clear_before_second=False,
             run_prompts=None, expect_tools=False):
    """Run the TUI once in a temp cwd with the given files.

    files: {filename: content} created in the cwd.
    expect_loaded / expect_not_loaded: substrings that must (not) appear on
        the startup screen (e.g. "Loaded CLAUDE.md (").
    expect_system: substring that must appear in the system message content
        sent to the server.
    expect_no_system: no system message may be sent.
    clear_before_second: send /clear between the first and a second prompt;
        the second request must still carry the system message.
    """
    with tempfile.TemporaryDirectory() as tmp:
        for fn, content in files.items():
            with open(os.path.join(tmp, fn), "w", encoding="utf-8") as f:
                f.write(content)
        capture = os.path.join(tmp, "capture.jsonl")
        with Server("context_server.py", env={"CONTEXT_CAPTURE": capture}) as url:
            cwd = os.getcwd()
            os.chdir(tmp)  # the TUI child inherits this cwd
            try:
                with TuiApp("llama-tui-dynamic", url=url, env=env,
                            cols=COLS, rows=ROWS) as tui:
                    tui.pump(1.0)  # startup + connect
                    screen = tui.screen_text()
                    for needle in expect_loaded:
                        checks.expect_in(f"{name}: {needle!r} shown", needle, screen)
                    for needle in expect_not_loaded:
                        checks.expect_not_in(f"{name}: {needle!r} not shown", needle, screen)

                    if run_prompts:
                        for p in run_prompts:
                            tui.send_line(f"/run {p}")
                            tui.pump(1.5)
                    else:
                        tui.send_line(prompt)
                        tui.pump(1.5)
                    if clear_before_second:
                        tui.send_line("/clear")
                        tui.pump(0.5)
                        tui.send_line("second prompt")
                        tui.pump(1.5)

                    reqs = captured_requests(capture)
                    checks.check(f"{name}: server got a request", len(reqs) >= 1)
                    if expect_tools:
                        # tools are fetched at connect and sent with every
                        # request - they must survive /clear and /run
                        for i, r in enumerate(reqs):
                            names = [t.get("function", {}).get("name")
                                     for t in r.get("tools", [])]
                            checks.check(f"{name}: tools present in request {i + 1}",
                                         "get_time" in names)
                    if not reqs:
                        return
                    msgs = reqs[-1].get("messages", [])
                    sysmsgs = system_messages(msgs)
                    if expect_no_system:
                        checks.check(f"{name}: no system message sent", not sysmsgs)
                    else:
                        checks.check(f"{name}: exactly one system message",
                                     len(sysmsgs) == 1)
                        if sysmsgs:
                            content = sysmsgs[0].get("content", "")
                            if expect_system:
                                checks.expect_in(f"{name}: system message content",
                                                 expect_system, content)
                            # the "Loaded ..." lines are local only
                            checks.expect_not_in(f"{name}: startup lines not sent to model",
                                                 "Loaded CLAUDE.md (", content)
                            checks.expect_not_in(f"{name}: startup lines not sent to model",
                                                 "Loaded AGENTS.md (", content)
            finally:
                os.chdir(cwd)


def main() -> int:
    checks = Checks()

    # --- both files present: two local lines, one combined system message
    scenario(checks, "both files",
             {"CLAUDE.md": "CLAUDE MARKER: build with make\n",
              "AGENTS.md": "AGENTS MARKER: never commit to main\n"},
             expect_loaded=("Loaded CLAUDE.md (", "Loaded AGENTS.md ("),
             expect_system="CLAUDE MARKER")
    # second marker checked separately (expect_system is a single substring)
    scenario(checks, "both files (agents marker)",
             {"CLAUDE.md": "CLAUDE MARKER: build with make\n",
              "AGENTS.md": "AGENTS MARKER: never commit to main\n"},
             expect_loaded=("Loaded AGENTS.md (",),
             expect_system="AGENTS MARKER")

    # --- only CLAUDE.md
    scenario(checks, "only CLAUDE.md",
             {"CLAUDE.md": "CLAUDE ONLY MARKER\n"},
             expect_loaded=("Loaded CLAUDE.md (",),
             expect_not_loaded=("Loaded AGENTS.md (",),
             expect_system="CLAUDE ONLY MARKER")

    # --- no files: nothing loaded, no system message
    scenario(checks, "no files", {},
             expect_not_loaded=("Loaded CLAUDE.md (", "Loaded AGENTS.md ("),
             expect_no_system=True)

    # --- empty CLAUDE.md: skipped silently
    scenario(checks, "empty CLAUDE.md",
             {"CLAUDE.md": "  \n\t\n"},
             expect_not_loaded=("Loaded CLAUDE.md (",),
             expect_no_system=True)

    # --- LLAMA_TUI_CONTEXT_FILE=/dev/null disables the feature
    scenario(checks, "disabled via /dev/null",
             {"CLAUDE.md": "SHOULD NOT BE LOADED\n",
              "AGENTS.md": "SHOULD NOT BE LOADED EITHER\n"},
             env={"LLAMA_TUI_CONTEXT_FILE": "/dev/null"},
             expect_not_loaded=("Loaded CLAUDE.md (", "Loaded AGENTS.md ("),
             expect_no_system=True)

    # --- LLAMA_TUI_CONTEXT_FILE=<file>: only that file is loaded
    scenario(checks, "custom context file",
             {"CLAUDE.md": "CLAUDE MUST BE IGNORED\n",
              "custom.md": "CUSTOM MARKER CONTENT\n"},
             env={"LLAMA_TUI_CONTEXT_FILE": "custom.md"},
             expect_loaded=("Loaded custom.md (",),
             expect_not_loaded=("Loaded CLAUDE.md (",),
             expect_system="CUSTOM MARKER CONTENT")

    # --- /clear keeps the context system message and the tools
    scenario(checks, "/clear keeps context",
             {"CLAUDE.md": "CLEAR TEST MARKER\n"},
             expect_loaded=("Loaded CLAUDE.md (",),
             expect_system="CLEAR TEST MARKER",
             clear_before_second=True,
             expect_tools=True)

    # --- /run: every queued prompt runs with a fresh context that still
    # carries the system message (and the tools)
    scenario(checks, "/run keeps context",
             {"CLAUDE.md": "RUN TEST MARKER\n", "AGENTS.md": "RUN AGENTS MARKER\n"},
             expect_loaded=("Loaded CLAUDE.md (", "Loaded AGENTS.md ("),
             expect_system="RUN TEST MARKER",
             run_prompts=["first queued prompt", "second queued prompt"],
             expect_tools=True)

    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())