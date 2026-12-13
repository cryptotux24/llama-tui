#!/usr/bin/env python3
"""Live-rate and /slots parsing tests, via the CLI modes (no pty needed).

Covers the regressions that mattered:
  - live rate works without --metrics (computed from /slots)
  - busy slots report a rate, idle slots report "-"
  - next_token as array (new servers) AND as object (old servers) parse
  - n_prompt_tokens feeds the per-slot ctx bar

Run via test/run_tests.sh or directly: python3 test/live_stats_test.py
"""
import os
import re
import socket
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
BIN = os.path.join(ROOT, "llama-stats")

PASS = 0
FAIL = 0


def ok(name):
    global PASS
    PASS += 1
    print(f"  ok   {name}")


def fail(name, detail=""):
    global FAIL
    FAIL += 1
    print(f"  FAIL {name}" + (f"  ({detail})" if detail else ""))


def check(name, cond, detail=""):
    ok(name) if cond else fail(name, detail)


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def start_mock(env_extra=None):
    port = free_port()
    env = {**os.environ, **(env_extra or {})}
    mock = subprocess.Popen([sys.executable, os.path.join(HERE, "stats_mock_server.py"), str(port)],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
    time.sleep(0.5)
    return mock, f"http://127.0.0.1:{port}"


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


ANSI = re.compile(r"\x1b\[[0-9;]*m")


def strip_ansi(s):
    return ANSI.sub("", s)


def slot_rows(text):
    """Extract slot table rows (lines starting with the slot id), ANSI-stripped."""
    rows = []
    for line in text.splitlines():
        plain = strip_ansi(line)
        if re.match(r"\s+\d+\s+(● busy|○ idle)", plain):
            rows.append(plain)
    return rows


def main():
    print("== live stats & parsing tests ==")

    # ---- 1. both busy: live rate + per-slot rates ------------------------
    mock, url = start_mock({"MOCK_BUSY_SLOTS": "2"})
    snap = watch_snapshot(url)
    rows = slot_rows(snap)
    check("two busy slots rendered", len(rows) == 2, f"rows={rows}")
    busy_with_rate = [r for r in rows if "tok/s" in r]
    check("both slots show live rate", len(busy_with_rate) == 2, f"rows={rows}")
    check("header busy summary", "2/2 busy" in snap)
    mock.terminate()

    # ---- 2. one idle: idle slot shows no rate ----------------------------
    mock, url = start_mock({"MOCK_BUSY_SLOTS": "1"})
    snap = watch_snapshot(url)
    rows = slot_rows(snap)
    busy = next((r for r in rows if "● busy" in r), "")
    idle = next((r for r in rows if "○ idle" in r), "")
    check("busy slot has rate", "tok/s" in busy, f"row={busy!r}")
    check("idle slot has no rate", idle.rstrip().endswith("-"), f"row={idle!r}")
    check("header shows 1/2 busy", "1/2 busy" in snap)
    mock.terminate()

    # ---- 3. live rate works without --metrics ----------------------------
    mock, url = start_mock({"MOCK_BUSY_SLOTS": "2", "MOCK_NO_METRICS": "1"})
    snap = watch_snapshot(url)
    check("no-metrics: live rate present", "live" in snap and "tok/s" in snap)
    check("no-metrics: hint shown", "--metrics" in snap)
    rows = slot_rows(snap)
    check("no-metrics: slots still have rates",
          all("tok/s" in r for r in rows) and len(rows) == 2, f"rows={rows}")
    mock.terminate()

    # ---- 4. next_token as array (new servers) ----------------------------
    mock, url = start_mock({"MOCK_BUSY_SLOTS": "1"})
    time.sleep(1.5)  # let decoded accumulate
    snap = run(["--plain", url]).stdout
    rows = slot_rows(snap)
    busy = next((r for r in rows if "● busy" in r), "")
    m = re.search(r"● busy\s+([\d,]+)", busy)
    decoded = int(m.group(1).replace(",", "")) if m else 0
    check("array next_token: decoded parsed", decoded > 0, f"decoded={decoded} row={busy!r}")
    # ctx bar must include prompt tokens: 1200 prompt + decoded, over 4096
    m2 = re.search(r"(\d+)%", busy)
    pct = int(m2.group(1)) if m2 else 0
    expected = int((1200 + decoded) / 4096 * 100)
    check("array next_token: ctx includes prompt tokens",
          abs(pct - expected) <= 2, f"pct={pct} expected~{expected} row={busy!r}")
    mock.terminate()

    # ---- 5. next_token as object (old servers) ---------------------------
    mock, url = start_mock({"MOCK_BUSY_SLOTS": "1", "MOCK_OLD_SLOTS": "1"})
    time.sleep(1.5)
    snap = run(["--plain", url]).stdout
    rows = slot_rows(snap)
    busy = next((r for r in rows if "● busy" in r), "")
    m = re.search(r"● busy\s+([\d,]+)", busy)
    decoded = int(m.group(1).replace(",", "")) if m else 0
    check("object next_token: decoded parsed", decoded > 0, f"decoded={decoded} row={busy!r}")
    # no n_prompt_tokens -> ctx bar is decoded-only (much smaller %)
    m2 = re.search(r"(\d+)%", busy)
    pct = int(m2.group(1)) if m2 else 0
    check("object next_token: ctx is decoded-only", pct <= 10, f"pct={pct} row={busy!r}")
    mock.terminate()

    # ---- 6. json output carries the raw slots ----------------------------
    mock, url = start_mock({"MOCK_BUSY_SLOTS": "1"})
    import json
    data = json.loads(run(["--json", url]).stdout)
    check("json: slots present", isinstance(data.get("slots"), list) and len(data["slots"]) == 2)
    nt = data["slots"][0].get("next_token")
    check("json: next_token array passthrough", isinstance(nt, list))
    mock.terminate()

    print(f"\npassed: {PASS}  failed: {FAIL}")
    return 1 if FAIL else 0


if __name__ == "__main__":
    sys.exit(main())