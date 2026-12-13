#!/bin/sh
# Run the full llama-stats test suite.
# Usage: test/run_tests.sh   (run from the project root; builds first)
set -eu

cd "$(dirname "$0")/.."

echo "== build =="
make -s ./llama-stats

rc=0

echo
bash test/smoke_test.sh || rc=1

echo
python3 test/live_stats_test.py || rc=1

echo
python3 test/tui_layout_test.py || rc=1

echo
if [ "$rc" -eq 0 ]; then
    echo "ALL TESTS PASSED"
else
    echo "SOME TESTS FAILED"
fi
exit "$rc"