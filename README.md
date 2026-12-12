# llama-tui

A lean TUI chat client for [llama.cpp](https://github.com/ggml-org/llama.cpp)'s
`llama-server` – written in pure C++17 **without external dependencies**
(only POSIX sockets, termios and ANSI escape codes).

## Features

- **Chat via OpenAI API**: `POST /v1/chat/completions` with SSE streaming
  (tokens are displayed live, including `reasoning_content` of reasoning models).
- **Tool support**: the client fetches `GET /tools` from the server and passes
  the `definition` fields (already OpenAI-compatible) into the chat request.
  When the model wants to call a tool (`tool_calls`), the client executes it
  via `POST /tools` (`{"tool": ..., "params": {...}}`) and returns the result
  as a `role: "tool"` message. The conversation then continues automatically
  (up to 8 tool rounds).
- **Performance display**:
  - Perf bar: `prompt_per_second`, `predicted_per_second`, token counts and
    `ms/tok` from the `timings` object of the respective completion.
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

The server must be started with `--jinja` (for tool calls) and optionally
`--tools all`, e.g.:

```sh
llama-server -m model.gguf --jinja --tools all --metrics
```

## Usage

| Key / Command        | Action                                        |
|----------------------|-----------------------------------------------|
| `ENTER`              | send message                                  |
| `CTRL+C`             | exit the app                                  |
| `←` / `→`            | move cursor in the input line                 |
| `↑` / `↓`            | previous/next input (history)                 |
| `HOME` / `END`, `CTRL+A` / `CTRL+E` | cursor to start/end of input |
| `CTRL+K` / `CTRL+U` / `CTRL+W` | delete to end / clear line / delete word |
| `DEL`                | delete codepoint at cursor                    |
| `/help`              | show help                                     |
| `/tools`             | show available server tools                   |
| `/props`             | show server properties                        |
| `/metrics`           | show engine metrics (needs `--metrics`)       |
| `/connect`           | (re)connect to the llama.cpp server           |
| `/clear`             | delete chat history                           |
| `/quit` `/q` `/exit` | exit the app                                  |

## Tests

Without a real llama-server everything can be tested with a mock:

```sh
python3 test/mock_server.py &                      # simulates llama-server on :8099
LLAMA_TUI_URL=http://127.0.0.1:8099 ./llama-tui    # then interactively
python3 test/tui_pty_test.py                       # automated test via a pty
python3 test/tui_overflow_test.py                  # regression: input/history visible when chat overflows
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