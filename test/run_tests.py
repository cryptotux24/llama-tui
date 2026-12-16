#!/usr/bin/env python3
"""Master test runner: builds the binaries, runs every suite and reports a
single pass/fail summary.

Every suite is self-contained: it starts the mock servers it needs
(framework.Server) on free ports, so there is no global server management and
no fixed-port juggling. Suites run as separate processes (isolation) from the
project root.

The live-server suite (suites/tui/live_server_test.py) runs against a real
llama-server when one is reachable (http://llama:8080, override with
LLAMA_LIVE_URL) and reports SKIP otherwise.

Usage:
    make test                 (preferred)
    python3 test/run_tests.py
"""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

# Suites in the order they should run. Each exits 0 when all its checks
# passed (or, for the live suite, when it was skipped), non-zero otherwise.
TUI_SUITES = [
    "suites/tui/tui_pty_test.py",
    "suites/tui/tui_overflow_test.py",
    "suites/tui/tui_features_test.py",
    "suites/tui/tui_edge_cases_test.py",
    "suites/tui/tui_scrollback_cap_test.py",
    "suites/tui/tui_live_rate_test.py",
    "suites/tui/tui_tools_format_test.py",
    "suites/tui/tui_tools_call_test.py",
    "suites/tui/tui_tools_legacy_test.py",
    "suites/tui/tui_skills_test.py",
    "suites/tui/tui_idle_silence_test.py",
    "suites/tui/tui_set_test.py",
    "suites/tui/tui_queue_test.py",
    "suites/tui/tui_context_test.py",
    "suites/tui/tui_save_test.py",
]
STATS_SUITES = [
    "suites/stats/smoke_test.py",
    "suites/stats/live_stats_test.py",
    "suites/stats/stats_layout_test.py",
    "suites/stats/stats_pty_test.py",
]
LIVE_SUITE = "suites/tui/live_server_test.py"
STRESS = "suites/tui/stress_pty_test.py"  # informational measurement, not pass/fail


def build() -> bool:
    """Clean-build both binaries; fail on any compiler warning/error."""
    print("=== build ===")
    subprocess.run(["make", "clean"], cwd=ROOT,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    proc = subprocess.run(["make", "all", "dynamic"], cwd=ROOT,
                          capture_output=True, text=True)
    out = proc.stdout + proc.stderr
    if proc.returncode != 0:
        print(out)
        print("build FAILED")
        return False
    if "warning:" in out or "error:" in out:
        print(out)
        print("build warnings!")
        return False
    print("build: clean (static + dynamic, no warnings)")
    return True


def run_suite(rel: str, capture: bool = False):
    """Run one suite; return (skipped, failed)."""
    print(f"\n=== {rel} ===")
    proc = subprocess.run([sys.executable, os.path.join(HERE, rel)], cwd=ROOT,
                          capture_output=capture, text=True)
    if capture:
        print(proc.stdout, end="")
        if proc.stderr:
            print(proc.stderr, end="", file=sys.stderr)
    skipped = capture and "SKIP" in proc.stdout
    return skipped, proc.returncode != 0


def main() -> int:
    if not build():
        return 1

    failed = []
    skipped = []
    for rel in TUI_SUITES + STATS_SUITES:
        skip, bad = run_suite(rel)
        if skip:
            skipped.append(rel)
        elif bad:
            failed.append(rel)

    # Live-server suite: runs against a real llama-server when reachable.
    skip, bad = run_suite(LIVE_SUITE, capture=True)
    if skip:
        skipped.append(LIVE_SUITE)
    elif bad:
        failed.append(LIVE_SUITE)

    print(f"\n=== {STRESS} (streaming speed) ===")
    subprocess.run([sys.executable, os.path.join(HERE, STRESS)], cwd=ROOT)

    print()
    if failed:
        print("SOME TESTS FAILED: " + ", ".join(failed))
        return 1
    if skipped:
        print("ALL TESTS PASSED (skipped: " + ", ".join(skipped) + ")")
    else:
        print("ALL TEST SUITES PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())