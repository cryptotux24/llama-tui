# llama-tui

A lean TUI chat client for [llama.cpp](https://github.com/ggml-org/llama.cpp)'s
`llama-server` – written in pure C++17 **without external dependencies**
(only POSIX sockets, termios and ANSI escape codes).

## Features

- **Chat via OpenAI API**: `POST /v1/chat/completions` with SSE streaming
  (tokens are displayed live, including `reasoning_content` of reasoning models).
  Streaming is event-driven (wake-up pipe) with frame pacing, so the display
  keeps up with servers producing 250+ tokens/s.
- **Tool support**: the client fetches `GET /tools` from the server and passes
  the `definition` fields (already OpenAI-compatible) into the chat request.
  When the model wants to call a tool (`tool_calls`), the client executes it
  via `POST /tools` (`{"tool": ..., "params": {...}}`) and returns the result
  as a `role: "tool"` message. The conversation then continues automatically
  (up to `LLAMA_TUI_MAX_TOOL_ROUNDS` rounds, default 50).
- **Activity indicator**: while the LLM is working, the status bar shows an
  animated spinner ("⠋ working") – also while waiting for the first token.
- **Live performance stats** (own thread, bottom bar):
  - while generating: the *current* tokens/s over a sliding ~1 s window
    (`live: …`) – it tracks the present speed, so it does not creep up when
    the server's rate changes (warm-up, reasoning → content transition),
  - while idle: engine-wide throughput from `/metrics` (`engine: …`),
  - after a completion: `prompt_per_second`, `predicted_per_second`, token
    counts and `ms/tok` from the `timings` object.
- **Scrollback buffer**: `PGUP`/`PGDN` scroll through the whole chat history;
  the buffer is bounded (`LLAMA_TUI_SCROLLBACK`, default 50000 lines) so long
  sessions do not grow without bound.
- **Long agentic sessions**: when the context window is exceeded (the last
  request used > 80% of `n_ctx`), old messages are dropped automatically
  (system prompt and recent messages are kept) so sessions can run for hours.
- **Performance display**:
  - `/metrics` (Prometheus): engine-wide data (prompt/decode tokens,
    throughput, active requests, context high-water) – if the server was
    started with `--metrics`.
  - `/props`: model path, build info, slots, `n_ctx`.

## Build

```sh
make            # statically linked binary (default)
make release    # static + stripped (smaller, ~420 KB)
make dynamic    # dynamically linked (for development only)
```

Requires only `g++` (C++17) and `make`. No other packages.

The default build is **statically linked** (`-static -no-pie`): the binary has
no runtime dependencies and therefore runs on any Linux distribution – not just
Alpine/musl. It is built against musl, which has no NSS modules, so
`getaddrinfo()` works even in a static binary (a known pitfall of statically
linked glibc binaries does not apply here).

## Run

```sh
./llama-tui                            # default: http://127.0.0.1:8080
./llama-tui http://llama-cpp:8080      # URL as argument
LLAMA_TUI_URL=http://host:8080 ./llama-tui
LLAMA_TUI_API_KEY=*** ./llama-tui      # if llama-server runs with an API key
./llama-tui --help                     # show help
```

### Configuration (environment variables)

| Variable                    | Default | Meaning                                |
|-----------------------------|---------|----------------------------------------|
| `LLAMA_TUI_URL`             | `http://127.0.0.1:8080` | server URL (CLI argument overrides) |
| `LLAMA_TUI_API_KEY`         | –       | bearer token                           |
| `LLAMA_TUI_HTTP_TIMEOUT`    | `10`    | info fetch timeout in s (`/props`, `/v1/models`, `/tools`, `/metrics`) |
| `LLAMA_TUI_TOOL_TIMEOUT`    | `120`   | tool execution timeout in s (`POST /tools`) |
| `LLAMA_TUI_MAX_TOOL_ROUNDS` | `50`    | tool-call rounds per chat turn         |
| `LLAMA_TUI_CONNECT_TIMEOUT` | `30`    | TCP connect timeout in s               |
| `LLAMA_TUI_SSE_TIMEOUT`     | `1800`  | overall deadline of one chat stream in s |
| `LLAMA_TUI_SCROLLBACK`      | `50000` | max chat lines kept in the scrollback (`0` = unlimited) |

The server must be started with `--jinja` (for tool calls) and optionally
`--tools all`, e.g.:

```sh
llama-server -m model.gguf --jinja --tools all --metrics
```

## Usage

| Key / Command        | Action                                        |
|----------------------|-----------------------------------------------|
| `ENTER`              | send message                                  |
| `CTRL+C`             | abort the current processing                  |
| `CTRL+D`             | exit the app (when the input line is empty)   |
| `/quit`              | exit the app                                  |
| `←` / `→`            | move cursor in the input line                 |
| `↑` / `↓`            | previous/next input (history)                 |
| `HOME` / `END`, `CTRL+A` / `CTRL+E` | cursor to start/end of input |
| `CTRL+K` / `CTRL+U` / `CTRL+W` | delete to end / clear line / delete word |
| `DEL`                | delete codepoint at cursor                    |
| `PGUP` / `PGDN`      | scroll the chat back/forward                  |
| `/help`              | show help                                     |
| `/tools`             | show available server tools                   |
| `/props`             | show server properties                        |
| `/metrics`           | show engine metrics (needs `--metrics`)       |
| `/connect`           | (re)connect to the llama.cpp server           |
| `/connect <url>`     | (re)connect to a different server, e.g. `/connect http://host:8080` (a bare `host:port` gets `http://` prepended) |
| `/clear`             | delete chat history                           |
| `/quit` `/q` `/exit` | exit the app                                  |

## Tests

Without a real llama-server everything can be tested with mocks. The master
runner builds the binaries, starts all helper servers and runs every suite:

```sh
./run_all_tests.sh
```

Individual suites (start the servers first, see below):

| Suite | Covers |
|-------|--------|
| `test/tui_pty_test.py`        | basic chat, tools, props/metrics, input editing |
| `test/tui_overflow_test.py`   | input/history visible when the chat overflows the screen |
| `test/tui_features_test.py`   | `/connect <url>`, activity spinner, live/engine perf stats, scrollback |
| `test/tui_edge_cases_test.py` | context trimming, tool-round limit, mid-stream drop, Ctrl+C mid-stream, resize, connection failure, env-var and `/connect` edge cases |
| `test/tui_scrollback_cap_test.py` | scrollback buffer stays bounded and the app survives heavy trimming |
| `test/tui_live_rate_test.py`  | live tokens/s tracks the present speed (reasoning → answer transition) |
| `test/tui_tools_format_test.py` | `/tools` output: descriptions cut to 2 lines, ellipsised, no dangling dash |
| `test/stress_pty_test.py`     | measures the render rate while streaming (needs `stress_server.py`) |

Helper servers (started by `run_all_tests.sh`):

```sh
python3 test/mock_server.py     &   # general-purpose mock on :8099
python3 test/stress_server.py 8098 1500 4 &   # fast streamer on :8098
python3 test/trim_server.py     &   # tiny n_ctx -> forces context trimming (:8096)
python3 test/toolloop_server.py &   # always returns a tool call (:8095)
python3 test/drop_server.py     &   # drops the connection mid-stream (:8094)
python3 test/reason_server.py   &   # slow reasoning -> fast answer (:8093)
python3 test/longdesc_server.py &   # long tool descriptions (:8092)
```

For interactive use:

```sh
LLAMA_TUI_URL=http://127.0.0.1:8099 ./llama-tui
```

## Structure

```
src/json.hpp   minimal JSON parser/serializer (header-only)
src/http.hpp   HTTP/1.1 client over sockets (incl. chunked + SSE)
src/http.cpp
src/main.cpp   TUI (rendering, input, chat/tool logic)
test/          mock server and tests
```

## Notes

- Only `http://` is supported (no TLS). For HTTPS, put a local reverse proxy
  (e.g. caddy/nginx) in front.
- The `/tools` endpoint format follows the internal server documentation
  (`tools/server/README-dev.md` in the llama.cpp repo); this endpoint is
  unstable and may change.