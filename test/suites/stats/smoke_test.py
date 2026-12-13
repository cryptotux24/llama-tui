#!/usr/bin/env python3
"""Smoke tests for llama-stats against the mock server (CLI modes).

Covers --help/--version, --plain, --json, the exit codes, auto-plain when
piped, watch mode, and the edge cases the mock can produce: no --metrics,
model still loading (503) and chunked transfer encoding.
"""
import json
import os
import subprocess
import sys
import time

# Allow running this suite standalone: put the test/ root on sys.path
# so the shared framework modules are importable.
sys.path.insert(0, os.path.abspath(os.path.join(
    os.path.dirname(os.path.abspath(__file__)), "..", "..")))

from framework import ROOT, Checks, Server

BIN = os.path.join(ROOT, "llama-stats")


def run(*args, timeout=10):
    proc = subprocess.run([BIN, *args], capture_output=True, text=True, timeout=timeout)
    return proc.returncode, proc.stdout


def json_parses(text: str) -> bool:
    try:
        json.loads(text)
        return True
    except json.JSONDecodeError:
        return False


def main() -> int:
    checks = Checks()

    with Server("stats_mock_server.py") as url:
        # --help / --version
        rc, out = run("--help")
        checks.check("help works", rc == 0 and "Usage: llama-stats" in out)
        rc, out = run("--version")
        checks.check("version works", rc == 0 and "llama-stats" in out)

        # --plain snapshot
        rc, out = run("--plain", url)
        checks.check("plain: health ok", "OK" in out)
        checks.check("plain: model shown", "test-model-7B-Q4_K_M.gguf" in out)
        checks.check("plain: throughput", "tok/s" in out)
        checks.check("plain: slots table", "busy" in out or "idle" in out)
        checks.check("plain: spec decode", "accepted" in out)
        checks.check("plain: lora", "lora 1" in out)
        checks.check("plain: ctx bar", "ctx" in out)
        checks.check("plain: uptime shown", "up" in out and "(est.)" not in out)

        # --json snapshot
        rc, out = run("--json", url)
        checks.check("json: valid", '"server"' in out)
        checks.check("json: parses", json_parses(out))
        checks.check("json: metrics parsed", '"llamacpp:prompt_tokens_total"' in out)
        checks.check("json: derived", '"live_tps"' in out)
        checks.check("json: uptime", '"uptime"' in out and '"tool_sec"' in out)

        # exit codes
        rc, _ = run("--plain", url)
        checks.check("exit 0 when reachable", rc == 0)
        rc, _ = run("--plain", "http://127.0.0.1:1")
        checks.check("exit 1 when unreachable", rc == 1)
        rc, _ = run("--bogus-flag")
        checks.check("exit 2 on usage error", rc == 2)

        # auto-plain when piped (no mode flag, stdout is a pipe)
        rc, out = run(url)
        checks.check("auto-plain when piped", "OK" in out)

        # watch mode runs (produces output, then we stop it)
        proc = subprocess.Popen([BIN, "--watch", "--interval", "0.5", url],
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                                text=True)
        time.sleep(2.5)
        proc.terminate()
        out, _ = proc.communicate(timeout=5)
        checks.check("watch mode runs", len(out) > 0)

    # server without --metrics: /metrics 404
    with Server("stats_mock_server.py", env={"MOCK_NO_METRICS": "1"}) as url:
        rc, out = run("--plain", url)
        checks.check("no-metrics: noted", "without --metrics" in out)
        checks.check("no-metrics: still shows slots",
                     "DECODED" in out or "decoded" in out)

    # model still loading: /health 503
    with Server("stats_mock_server.py", env={"MOCK_LOADING": "1"}) as url:
        rc, out = run("--plain", url)
        checks.check("loading: shown", "LOADING" in out)
        checks.check("loading: exit 0 (reachable)", rc == 0)

    # chunked transfer encoding
    with Server("stats_mock_server.py", env={"MOCK_CHUNKED": "1"}) as url:
        rc, out = run("--plain", url)
        checks.check("chunked: parsed", "test-model-7B-Q4_K_M.gguf" in out)
        rc, out = run("--json", url)
        checks.check("chunked: json parses", json_parses(out))

    return checks.summary()


if __name__ == "__main__":
    sys.exit(main())