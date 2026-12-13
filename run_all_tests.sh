#!/bin/bash
# Master test runner: builds, starts the helper servers, runs every suite and
# the speed measurement, then reports a single pass/fail summary.
cd /workspace/llama-tui || exit 1

echo "=== build ==="
make clean >/dev/null 2>&1
make >/tmp/build_static.log 2>&1 || { echo "static build FAILED"; cat /tmp/build_static.log; exit 1; }
make dynamic >/tmp/build_dynamic.log 2>&1 || { echo "dynamic build FAILED"; cat /tmp/build_dynamic.log; exit 1; }
grep -iE 'warning|error' /tmp/build_static.log /tmp/build_dynamic.log && { echo "build warnings!"; exit 1; }
echo "build: clean (static + dynamic, no warnings)"

# helper servers
python3 test/mock_server.py     &>/tmp/mock.log     & echo $! > /tmp/mock.pid
python3 test/trim_server.py     &>/tmp/trim.log     & echo $! > /tmp/trim.pid
python3 test/toolloop_server.py &>/tmp/toolloop.log & echo $! > /tmp/toolloop.pid
python3 test/drop_server.py     &>/tmp/drop.log     & echo $! > /tmp/drop.pid
python3 test/reason_server.py   &>/tmp/reason.log   & echo $! > /tmp/reason.pid
python3 test/longdesc_server.py &>/tmp/longdesc.log & echo $! > /tmp/longdesc.pid
python3 test/toolcall_server.py &>/tmp/toolcall.log & echo $! > /tmp/toolcall.pid
python3 test/queue_server.py   &>/tmp/queue.log   & echo $! > /tmp/queue.pid
python3 test/legacy_tools_server.py &>/tmp/legacy.log & echo $! > /tmp/legacy.pid
python3 test/stress_server.py 8098 1500 4 &>/tmp/stress.log & echo $! > /tmp/stress.pid
sleep 1

FAIL=0
run() {
  echo
  echo "=== $1 ==="
  python3 "$1"; local rc=$?
  [ $rc -ne 0 ] && FAIL=1
}

run test/tui_pty_test.py
run test/tui_overflow_test.py
run test/tui_features_test.py
run test/tui_edge_cases_test.py
run test/tui_scrollback_cap_test.py
run test/tui_live_rate_test.py
run test/tui_tools_format_test.py
run test/tui_tools_call_test.py
run test/tui_tools_legacy_test.py
run test/tui_idle_silence_test.py
run test/tui_set_test.py
run test/tui_queue_test.py

echo
echo "=== llama-stats dashboard (builds + own mock server) ==="
sh test/run_stats_tests.sh || FAIL=1

echo
echo "=== streaming speed (render rate while 241 tok/s stream) ==="
python3 test/stress_pty_test.py 8098 1500 ./llama-tui-dynamic

for f in /tmp/mock.pid /tmp/trim.pid /tmp/toolloop.pid /tmp/drop.pid /tmp/reason.pid /tmp/longdesc.pid /tmp/toolcall.pid /tmp/legacy.pid /tmp/stress.pid /tmp/queue.pid; do
  kill "$(cat $f)" 2>/dev/null
done

echo
if [ $FAIL -eq 0 ]; then echo "ALL TEST SUITES PASSED"; else echo "SOME TESTS FAILED"; fi
exit $FAIL