#!/usr/bin/env python3
"""Tests the /run prompt queue.

/run <prompt> queues one prompt; each queued prompt runs as its own chat
turn with a fresh context (the history is reset before the turn). /queue
lists the queue, /queue rm <n> removes one entry, CTRL+C kills the whole
queue and /clear clears everything (history, queue, screen).
"""
import json
import sys
import urllib.request

import os

# Allow running this suite standalone: put the test/ root on sys.path
# so the shared framework modules are importable.
sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import Checks, Server, TuiApp

COLS, ROWS = 100, 30


def server_requests(url: str):
    with urllib.request.urlopen(url + "/requests", timeout=5) as r:
        return json.loads(r.read())


def server_reset(url: str) -> None:
    urllib.request.urlopen(url + "/reset", timeout=5).read()


def main() -> int:
    checks = Checks()
    with Server("queue_server.py") as url:
        with TuiApp("llama-tui-dynamic", url=url, cols=COLS, rows=ROWS) as tui:
            tui.pump(1.0)  # startup + connect

            def send(cmd: str, wait: float = 0.15) -> None:
                tui.send_line(cmd)
                tui.pump(wait)

            # ------------------------- phase 1: three queued prompts, fresh contexts
            server_reset(url)
            mark = tui.mark()
            send("/run alpha")   # starts a worker immediately
            send("/run beta")    # queued while the worker is busy
            send("/run gamma")   # queued
            tui.pump(6.0)        # 3 turns x ~1.2 s + margin
            phase = tui.text_since(mark)

            reqs = server_requests(url)
            checks.check("three requests reached the server", len(reqs) == 3)
            checks.check("every prompt ran with a fresh context (1 message)",
                         all(r["n_messages"] == 1 for r in reqs))
            checks.check("prompts ran in queue order",
                         [r["last_user"] for r in reqs] == ["alpha", "beta", "gamma"])
            # The echo shows the queue depth at queue time. alpha is popped
            # immediately by the worker it started, so beta is queued as depth
            # 1 and gamma as depth 2 (alpha's turn takes ~1.2 s, far longer
            # than the send interval).
            checks.check("queue depth echoed",
                         "Queued (1): alpha" in phase
                         and "Queued (1): beta" in phase
                         and "Queued (2): gamma" in phase)
            checks.check("fresh-context separators shown",
                         phase.count("new chat (fresh context)") == 2)
            checks.check("each prompt echoed when it starts",
                         "You: alpha" in phase and "You: beta" in phase
                         and "You: gamma" in phase)

            # ------------------------- phase 2: /queue lists, /queue rm removes
            server_reset(url)
            mark = tui.mark()
            send("/run p1")      # starts immediately
            send("/run p2")      # queued
            send("/run p3")      # queued
            send("/queue")       # lists the waiting prompts (p2, p3)
            tui.pump(0.4)
            phase = tui.text_since(mark)
            checks.check("queue lists waiting prompts",
                         "1. p2" in phase and "2. p3" in phase)

            send("/queue rm 1")  # removes p2
            tui.pump(0.4)
            phase = tui.text_since(mark)
            checks.check("rm removes the entry", "Removed: p2" in phase)

            send("/queue rm 9")  # out of range
            tui.pump(0.3)
            phase = tui.text_since(mark)
            checks.check("rm rejects out-of-range index",
                         "No prompt 9 in the queue" in phase)

            tui.pump(5.0)        # let p1 and p3 finish
            reqs = server_requests(url)
            checks.check("removed prompt never ran",
                         [r["last_user"] for r in reqs] == ["p1", "p3"])

            # ------------------------- phase 3: CTRL+C kills the whole queue
            server_reset(url)
            mark = tui.mark()
            send("/run c1")      # starts immediately
            send("/run c2")      # queued
            send("/run c3")      # queued
            tui.send("\x03")     # CTRL+C
            tui.pump(0.4)
            phase = tui.text_since(mark)
            checks.check("ctrl+c reports the queue was cleared",
                         "queue cleared" in phase)

            tui.pump(3.0)
            reqs = server_requests(url)
            checks.check("queued prompts killed by ctrl+c",
                         [r["last_user"] for r in reqs] == ["c1"])

            # ------------------------- phase 4: /clear clears everything
            server_reset(url)
            mark = tui.mark()
            send("/run d1")      # starts immediately
            send("/run d2")      # queued
            send("/clear")       # clears history, queue and screen; aborts d1
            tui.pump(0.4)
            send("/queue")
            tui.pump(0.4)
            phase = tui.text_since(mark)
            checks.check("clear emptied the queue", "Queue is empty." in phase)

            tui.pump(3.0)
            reqs = server_requests(url)
            checks.check("clear stopped the batch (d2 never ran)",
                         [r["last_user"] for r in reqs] == ["d1"])
    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())