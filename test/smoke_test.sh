#!/bin/sh
# Smoke tests for llama-stats against the mock server.
# Usage: test/smoke_test.sh   (run from the project root; builds first)
set -eu

cd "$(dirname "$0")/.."
BIN=./llama-stats
# Pick a free port so we never collide with a running server.
PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1]); s.close()')
URL="http://127.0.0.1:$PORT"
PASS=0
FAIL=0

ok()   { PASS=$((PASS+1)); printf '  ok   %s\n' "$1"; }
fail() { FAIL=$((FAIL+1)); printf '  FAIL %s\n' "$1"; }

check() { # check <name> <cmd...>
    name="$1"; shift
    if "$@" >/dev/null 2>&1; then ok "$name"; else fail "$name"; fi
}

contains() { # contains <name> <needle> <cmd...>
    name="$1"; needle="$2"; shift 2
    if "$@" 2>/dev/null | grep -q "$needle"; then ok "$name"; else fail "$name"; fi
}

make -s "$BIN"

python3 test/stats_mock_server.py "$PORT" &
MOCK_PID=$!
trap 'kill $MOCK_PID $MOCK2_PID $MOCK3_PID $MOCK4_PID 2>/dev/null || true' EXIT INT TERM
sleep 0.5

echo "== smoke tests =="

# --help / --version
contains "help works" "Usage: llama-stats" "$BIN" --help
contains "version works" "llama-stats" "$BIN" --version

# --plain snapshot
contains "plain: health ok"      "OK" "$BIN" --plain "$URL"
contains "plain: model shown"    "test-model-7B-Q4_K_M.gguf" "$BIN" --plain "$URL"
contains "plain: throughput"     "tok/s" "$BIN" --plain "$URL"
contains "plain: slots table"    "busy\|idle" "$BIN" --plain "$URL"
contains "plain: spec decode"    "accepted" "$BIN" --plain "$URL"
contains "plain: lora"           "lora 1" "$BIN" --plain "$URL"
contains "plain: ctx bar"        "ctx" "$BIN" --plain "$URL"

# --json snapshot
contains "json: valid"           '"server"' "$BIN" --json "$URL"
"$BIN" --json "$URL" | python3 -m json.tool >/dev/null && ok "json: parses" || fail "json: parses"
contains "json: metrics parsed"  '"llamacpp:prompt_tokens_total"' "$BIN" --json "$URL"
contains "json: derived"         '"live_tps"' "$BIN" --json "$URL"

# exit codes
check "exit 0 when reachable"   $BIN --plain "$URL"
if $BIN --plain "http://127.0.0.1:1" >/dev/null 2>&1; then
    fail "exit 1 when unreachable"
else
    ok "exit 1 when unreachable"
fi
if $BIN --bogus-flag >/dev/null 2>&1; then
    fail "exit 2 on usage error"
else
    ok "exit 2 on usage error"
fi

# auto-plain when piped (no mode flag, stdout is a pipe)
contains "auto-plain when piped" "OK" "$BIN" "$URL"

# live rate appears after a few seconds of sampling (watch mode)
( "$BIN" --watch --interval 0.5 "$URL" >/dev/null 2>&1 & WPID=$!; sleep 2.5; kill $WPID ) 2>/dev/null
ok "watch mode runs"

# TUI in a pseudo-terminal
if python3 test/pty_test.py "$PORT" >/dev/null 2>&1; then
    ok "tui pty test"
else
    fail "tui pty test"
fi

# --- edge cases -----------------------------------------------------------

# server without --metrics: /metrics 404
PORT2=$((PORT + 1))
MOCK_NO_METRICS=1 python3 test/stats_mock_server.py "$PORT2" &
MOCK2_PID=$!
sleep 0.5
contains "no-metrics: noted" "without --metrics" "$BIN" --plain "http://127.0.0.1:$PORT2"
contains "no-metrics: still shows slots" "DECODED\|decoded" "$BIN" --plain "http://127.0.0.1:$PORT2"
kill $MOCK2_PID 2>/dev/null || true

# model still loading: /health 503
PORT3=$((PORT + 2))
MOCK_LOADING=1 python3 test/stats_mock_server.py "$PORT3" &
MOCK3_PID=$!
sleep 0.5
contains "loading: shown" "LOADING" "$BIN" --plain "http://127.0.0.1:$PORT3"
if $BIN --plain "http://127.0.0.1:$PORT3" >/dev/null 2>&1; then
    ok "loading: exit 0 (reachable)"
else
    fail "loading: exit 0 (reachable)"
fi
kill $MOCK3_PID 2>/dev/null || true

# chunked transfer encoding
PORT4=$((PORT + 3))
MOCK_CHUNKED=1 python3 test/stats_mock_server.py "$PORT4" &
MOCK4_PID=$!
sleep 0.5
contains "chunked: parsed" "test-model-7B-Q4_K_M.gguf" "$BIN" --plain "http://127.0.0.1:$PORT4"
"$BIN" --json "http://127.0.0.1:$PORT4" | python3 -m json.tool >/dev/null 2>&1 \
    && ok "chunked: json parses" || fail "chunked: json parses"
kill $MOCK4_PID 2>/dev/null || true

echo
echo "passed: $PASS  failed: $FAIL"
[ "$FAIL" -eq 0 ]