#!/usr/bin/env python3
"""Master test runner: builds the binaries, runs every suite and reports a
single pass/fail summary. Replaces run_all_tests.sh.

Every suite is self-contained: it starts the mock servers it needs
(framework.Server) on free ports, so there is no global server management
and no fixed-port juggling. Suites run as separate processes (isolation),
from the project root.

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
# passed, non-zero otherwise.
TUI_SUITES = [
    "tui_pty_test.py",
    "tui_overflow_test.py",
    "tui_features_test.py",
    "tui_edge_cases_test.py",
    "tui_scrollback_cap_test.py",
    "tui_live_rate_test.py",
    "tui_tools_format_test.py",
    "tui_tools_call_test.py",
    "tui_tools_legacy_test.py",
    "tui_idle_silence_test.py",
    "tui_set_test.py",
    "tui_queue_test.py",
]
STATS_SUITES = [
    "smoke_test.py",
    "live_stats_test.py",
    "tui_layout_test.py",
    "pty_test.py",
]
STRESS = "stress_pty_test.py"  # informational measurement, not pass/fail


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


def run_suite(name: str) -> bool:
    print(f"\n=== {name} ===")
    proc = subprocess.run([sys.executable, os.path.join(HERE, name)], cwd=ROOT)
    return proc.returncode == 0


def main() -> int:
    if not build():
        return 1

    failed = []
    for name in TUI_SUITES + STATS_SUITES:
        if not run_suite(name):
            failed.append(name)

    print(f"\n=== {STRESS} (streaming speed) ===")
    subprocess.run([sys.executable, os.path.join(HERE, STRESS)], cwd=ROOT)

    print()
    if failed:
        print("SOME TESTS FAILED: " + ", ".join(failed))
        return 1
    print("ALL TEST SUITES PASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())