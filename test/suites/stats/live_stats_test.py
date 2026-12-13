#!/usr/bin/env python3
"""Live-rate and /slots parsing tests, via the CLI modes (no pty needed).

Covers the regressions that mattered:
  - live rate works without --metrics (computed from /slots)
  - busy slots report a rate, idle slots report "-"
  - next_token as array (new servers) AND as object (old servers) parse
  - n_prompt_tokens feeds the per-slot ctx bar

Run via `make test` or directly: python3 test/live_stats_test.py
"""
import json
import os
import re
import subprocess
import sys
import time

# Allow running this suite standalone: put the test/ root on sys.path
# so the shared framework modules are importable.
sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import ROOT, Checks, Server

BIN = os.path.join(ROOT, "llama-stats")
ANSI = re.compile(r"\x1b\[[0-9;]*m")


def strip_ansi(s: str) -> str:
    return ANSI.sub("", s)


def slot_rows(text: str):
    """Extract slot table rows (lines starting with the slot id), ANSI-stripped."""
    rows = []
    for line in text.splitlines():
        plain = strip_ansi(line)
        if re.match(r"\s+\d+\s+(● busy|○ idle)", plain):
            rows.append(plain)
    return rows


def run(args, timeout=10):
    return subprocess.run([BIN] + args, capture_output=True, text=True, timeout=timeout)


def watch_snapshot(url, seconds=3.5, interval=0.5):
    """Run --watch for a while, return the last snapshot's text."""
    proc = subprocess.Popen([BIN, "--watch", "--interval", str(interval), url],
                            stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    time.sleep(seconds)
    proc.terminate()
    out, _ = proc.communicate(timeout=5)
    # snapshots are separated by the clear sequence
    parts = out.split("\x1b[H\x1b[2J")
    return parts[-1] if parts else out


def main() -> int:
    checks = Checks()
    print("== live stats & parsing tests ==")

    # ---- 1. both busy: live rate + per-slot rates ------------------------
    with Server("stats_mock_server.py", env={"MOCK_BUSY_SLOTS": "2"}) as url:
        snap = watch_snapshot(url)
        rows = slot_rows(snap)
        checks.check("two busy slots rendered", len(rows) == 2)
        busy_with_rate = [r for r in rows if "tok/s" in r]
        checks.check("both slots show live rate", len(busy_with_rate) == 2)
        checks.expect_in("header busy summary", "2/2 busy", snap)

    # ---- 2. one idle: idle slot shows no rate ----------------------------
    with Server("stats_mock_server.py", env={"MOCK_BUSY_SLOTS": "1"}) as url:
        snap = watch_snapshot(url)
        rows = slot_rows(snap)
        busy = next((r for r in rows if "● busy" in r), "")
        idle = next((r for r in rows if "○ idle" in r), "")
        checks.check("busy slot has rate", "tok/s" in busy)
        checks.check("idle slot has no rate", idle.rstrip().endswith("-"))
        checks.expect_in("header shows 1/2 busy", "1/2 busy", snap)

    # ---- 3. live rate works without --metrics ----------------------------
    with Server("stats_mock_server.py",
                env={"MOCK_BUSY_SLOTS": "2", "MOCK_NO_METRICS": "1"}) as url:
        snap = watch_snapshot(url)
        checks.check("no-metrics: live rate present", "live" in snap and "tok/s" in snap)
        checks.expect_in("no-metrics: hint shown", "--metrics", snap)
        rows = slot_rows(snap)
        checks.check("no-metrics: slots still have rates",
                     all("tok/s" in r for r in rows) and len(rows) == 2)

    # ---- 4. next_token as array (new servers) ----------------------------
    with Server("stats_mock_server.py", env={"MOCK_BUSY_SLOTS": "1"}) as url:
        time.sleep(1.5)  # let decoded accumulate
        snap = run(["--plain", url]).stdout
        rows = slot_rows(snap)
        busy = next((r for r in rows if "● busy" in r), "")
        m = re.search(r"● busy\s+([\d,]+)", busy)
        decoded = int(m.group(1).replace(",", "")) if m else 0
        checks.check("array next_token: decoded parsed", decoded > 0)
        # ctx bar must include prompt tokens: 1200 prompt + decoded, over 4096
        m2 = re.search(r"(\d+)%", busy)
        pct = int(m2.group(1)) if m2 else 0
        expected = int((1200 + decoded) / 4096 * 100)
        checks.check("array next_token: ctx includes prompt tokens",
                     abs(pct - expected) <= 2)

    # ---- 5. next_token as object (old servers) ---------------------------
    with Server("stats_mock_server.py",
                env={"MOCK_BUSY_SLOTS": "1", "MOCK_OLD_SLOTS": "1"}) as url:
        time.sleep(1.5)
        snap = run(["--plain", url]).stdout
        rows = slot_rows(snap)
        busy = next((r for r in rows if "● busy" in r), "")
        m = re.search(r"● busy\s+([\d,]+)", busy)
        decoded = int(m.group(1).replace(",", "")) if m else 0
        checks.check("object next_token: decoded parsed", decoded > 0)
        # no n_prompt_tokens -> ctx bar is decoded-only (much smaller %)
        m2 = re.search(r"(\d+)%", busy)
        pct = int(m2.group(1)) if m2 else 0
        checks.check("object next_token: ctx is decoded-only", pct <= 10)

    # ---- 6. json output carries the raw slots ----------------------------
    with Server("stats_mock_server.py", env={"MOCK_BUSY_SLOTS": "1"}) as url:
        data = json.loads(run(["--json", url]).stdout)
        checks.check("json: slots present",
                     isinstance(data.get("slots"), list) and len(data["slots"]) == 2)
        nt = data["slots"][0].get("next_token")
        checks.check("json: next_token array passthrough", isinstance(nt, list))

    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())