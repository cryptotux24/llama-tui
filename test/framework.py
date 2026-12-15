#!/usr/bin/env python3
"""Shared test framework for the llama-tui / llama-stats test suites.

Everything the suites need, in one place - no more copy-pasted spawn/pump/
check boilerplate:

    from framework import Checks, Server, TuiApp

    checks = Checks()
    with Server("mock_server.py") as url:
        with TuiApp(url=url) as tui:
            tui.pump(1.0)
            tui.send("/props\n")
            tui.pump(0.5)
            checks.expect_in("props shown", "mock-model", tui.text)
    sys.exit(checks.summary())

- ``Server`` runs a mock server script (test/<script>) on a free port and
  waits until it accepts connections; the port is picked dynamically, so
  suites never collide and need no global server management.
- ``TuiApp`` runs a TUI binary in a pty: send keys, pump output, rebuild
  the screen, wait for patterns - and cleans the child up on exit.
- ``Checks`` collects pass/fail results and prints a summary.
"""
import fcntl
import os
import pty
import select
import socket
import struct
import subprocess
import sys
import termios
import time
from typing import Dict, List, Optional, Union

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

# Row rewrites (ESC[2K) are what make terminals drop a mouse selection;
# the idle-silence test counts them.
ROW_REWRITE = b"\x1b[2K"


def free_port() -> int:
    """Return a port that is free right now (good enough for test mocks)."""
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


LIVE_URL_DEFAULT = "http://llama:8080"


def live_url(timeout: float = 2.0) -> Optional[str]:
    """Return the live llama-server URL when it is reachable, else None.

    The URL can be overridden with the LLAMA_LIVE_URL environment variable.
    """
    url = os.environ.get("LLAMA_LIVE_URL", LIVE_URL_DEFAULT)
    rest = url.split("://", 1)[-1].split("/", 1)[0]
    host, port = "127.0.0.1", 8080
    if ":" in rest:
        host, port_s = rest.split(":", 1)
        try:
            port = int(port_s)
        except ValueError:
            return None
    elif rest:
        host = rest
    try:
        with socket.create_connection((host, port), timeout=timeout):
            return url
    except OSError:
        return None


class Server:
    """A mock server script running on a free port (context manager).

    Usage::

        with Server("mock_server.py") as url:      # http://127.0.0.1:<port>
            with Server("stats_mock_server.py", env={"MOCK_BUSY_SLOTS": "2"}) as url2:
                ...

    The script is started as ``python3 test/mocks/<script> <port> [args...]``;
    extra env vars can be passed via ``env``. The server is terminated when
    the context exits.
    """

    def __init__(self, script: str, *args: str,
                 env: Optional[Dict[str, str]] = None, timeout: float = 5.0):
        self.script = script if os.path.isabs(script) else os.path.join(HERE, "mocks", script)
        self.args = [str(a) for a in args]
        self.env = env or {}
        self.timeout = timeout
        self.port = free_port()
        self._proc: Optional[subprocess.Popen] = None

    @property
    def url(self) -> str:
        return f"http://127.0.0.1:{self.port}"

    def __enter__(self) -> str:
        env = {**os.environ, **self.env}
        self._proc = subprocess.Popen(
            [sys.executable, self.script, str(self.port), *self.args],
            env=env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        self._wait_ready()
        return self.url

    def _wait_ready(self) -> None:
        deadline = time.time() + self.timeout
        while time.time() < deadline:
            if self._proc.poll() is not None:
                raise RuntimeError(f"{self.script} exited early "
                                   f"(rc={self._proc.returncode})")
            try:
                with socket.create_connection(("127.0.0.1", self.port), timeout=0.1):
                    return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError(f"{self.script} did not come up on port {self.port}")

    def __exit__(self, *exc) -> None:
        if self._proc is not None and self._proc.poll() is None:
            self._proc.terminate()
            try:
                self._proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self._proc.kill()


class TuiApp:
    """A TUI binary running in a pty (context manager).

    Usage::

        with TuiApp(url="http://127.0.0.1:8099") as tui:
            tui.pump(1.0)              # startup + connect
            tui.send("/tools\n")       # a command (str is encoded)
            tui.send_key(b"\\x03")     # raw bytes (CTRL+C, arrow keys, ...)
            tui.pump(0.5)
            assert "MCP servers" in tui.text

    ``cols``/``rows`` set the pty window size. ``tui.screen()`` rebuilds the
    final screen from the whole output stream (works with diff rendering).
    On exit the app is asked to quit (``/quit`` for llama-tui, ``q`` for
    llama-stats - override via ``quit_seq``) and reaped.
    """

    def __init__(self, binary: str = "llama-tui-dynamic",
                 url: Optional[str] = None,
                 env: Optional[Dict[str, str]] = None,
                 cols: int = 100, rows: int = 30,
                 args: Optional[List[str]] = None,
                 quit_seq: Union[str, bytes] = "/quit\n",
                 cwd: Optional[str] = None):
        self.cols, self.rows = cols, rows
        self._quit_seq = quit_seq
        self._chunks: List[str] = []
        self._nbytes = 0
        self._nrewrites = 0
        self._alive = True

        binary = binary if os.path.isabs(binary) else os.path.join(ROOT, binary)
        argv = [binary, *(args or [])]

        self.exit_status = None  # set by close() once the child was reaped
        self.pid, self.fd = pty.fork()
        if self.pid == 0:  # child: set up the env and exec
            child_env = dict(os.environ)
            child_env["TERM"] = "xterm-256color"
            if url is not None:
                child_env["LLAMA_TUI_URL"] = url
            child_env.update(env or {})
            if cwd is not None:
                os.chdir(cwd)
            try:
                os.execve(binary, argv, child_env)
            except OSError as e:  # pragma: no cover - child-side failure
                sys.stderr.write(f"execve failed: {e}\n")
                os._exit(127)
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ,
                    struct.pack("HHHH", rows, cols, 0, 0))

    # ---- input ----------------------------------------------------------

    def send(self, data: Union[str, bytes]) -> None:
        """Write data to the pty (str is encoded as UTF-8)."""
        if isinstance(data, str):
            data = data.encode()
        os.write(self.fd, data)

    def send_line(self, text: str) -> None:
        """Write text plus ENTER."""
        self.send(text + "\n")

    # ---- output ---------------------------------------------------------

    def pump(self, duration: float):
        """Read output for ``duration`` seconds; append it to the record.

        Returns ``(nbytes, n_row_rewrites)`` read during this call - the
        idle-silence test uses the rewrite count.
        """
        nbytes = 0
        rewrites = 0
        end = time.time() + duration
        while time.time() < end:
            r, _, _ = select.select([self.fd], [], [], 0.02)
            if r:
                try:
                    data = os.read(self.fd, 1 << 20)
                except OSError:
                    self._alive = False
                    return nbytes, rewrites
                if not data:
                    self._alive = False
                    return nbytes, rewrites
                self._chunks.append(data.decode("utf-8", "replace"))
                nbytes += len(data)
                rewrites += data.count(ROW_REWRITE)
        self._nbytes += nbytes
        self._nrewrites += rewrites
        return nbytes, rewrites

    @property
    def text(self) -> str:
        """Everything the app has written so far."""
        return "".join(self._chunks)

    def mark(self) -> int:
        """Current position in the output stream (for text_since)."""
        return len(self._chunks)

    def text_since(self, mark: int) -> str:
        """Everything written since the given mark()."""
        return "".join(self._chunks[mark:])

    def text_upto(self, mark: int) -> str:
        """Everything written before the given mark()."""
        return "".join(self._chunks[:mark])

    @property
    def nbytes(self) -> int:
        return self._nbytes

    @property
    def nrewrites(self) -> int:
        return self._nrewrites

    def screen(self) -> List[str]:
        """Rebuild the final screen (list of lines) from the whole stream."""
        from tui_screen import screen_lines
        return screen_lines(self.text, self.rows, self.cols)

    def screen_text(self) -> str:
        return "\n".join(self.screen())

    def wait_for(self, pattern: str, timeout: float = 5.0,
                 poll: float = 0.05) -> bool:
        """Pump until ``pattern`` appears in the output (or timeout)."""
        deadline = time.time() + timeout
        while time.time() < deadline:
            if pattern in self.text:
                return True
            self.pump(poll)
        return pattern in self.text

    # ---- window / lifecycle ---------------------------------------------

    def resize(self, cols: int, rows: int) -> None:
        self.cols, self.rows = cols, rows
        fcntl.ioctl(self.fd, termios.TIOCSWINSZ,
                    struct.pack("HHHH", rows, cols, 0, 0))

    def alive(self) -> bool:
        try:
            pid, _ = os.waitpid(self.pid, os.WNOHANG)
            return pid == 0
        except ChildProcessError:
            return False

    def close(self, quit_seq: Optional[Union[str, bytes]] = None) -> None:
        """Ask the app to quit, reap it and close the pty."""
        if quit_seq is None:
            quit_seq = self._quit_seq
        try:
            self.send(quit_seq)
            self.pump(0.5)
        except OSError:
            pass
        try:
            pid, status = os.waitpid(self.pid, os.WNOHANG)
            if pid != 0:
                self.exit_status = status
        except ChildProcessError:
            pass
        try:
            os.close(self.fd)
        except OSError:
            pass

    @property
    def exit_code(self) -> Optional[int]:
        """The child's exit code, or None if it did not exit cleanly."""
        if self.exit_status is None:
            return None
        if os.WIFEXITED(self.exit_status):
            return os.WEXITSTATUS(self.exit_status)
        return None

    def __enter__(self) -> "TuiApp":
        return self

    def __exit__(self, *exc) -> None:
        self.close()


class Checks:
    """Collects pass/fail results and prints a summary at the end."""

    def __init__(self, verbose: bool = True):
        self.results: List[tuple] = []
        self.verbose = verbose

    def check(self, name: str, cond: bool) -> bool:
        self.results.append((name, bool(cond)))
        if self.verbose:
            print(("PASS " if cond else "FAIL ") + name)
        return bool(cond)

    def expect_in(self, name: str, needle: str, haystack: str) -> bool:
        return self.check(name, needle in haystack)

    def expect_not_in(self, name: str, needle: str, haystack: str) -> bool:
        return self.check(name, needle not in haystack)

    @property
    def failed(self) -> List[str]:
        return [name for name, ok in self.results if not ok]

    def summary(self) -> int:
        """Print the tally; return the process exit code (0 = all passed)."""
        passed = sum(1 for _, ok in self.results if ok)
        total = len(self.results)
        print(f"\n{passed}/{total} checks passed")
        for name in self.failed:
            print(f"  FAILED: {name}")
        return 0 if passed == total else 1