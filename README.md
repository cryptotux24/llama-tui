# llama-tui

A lean TUI chat client for [llama.cpp](https://github.com/ggml-org/llama.cpp)'s
`llama-server` – written in pure C++17 **without external dependencies**
(only POSIX sockets, termios and ANSI escape codes).

The project builds **two standalone static binaries** that share the same
`http`/`json` libraries (no code duplication):

- **`llama-tui`** – the TUI chat client (this README, below).
- **`llama-stats`** – a read-only TUI dashboard for server status and
  performance (see [llama-stats](#llama-stats-dashboard) below).

## Screenshots

**Chat** – a turn with a tool call, the streamed answer and the live
performance stats in the bottom bar:

![Chat with tool call and live stats](docs/screenshots/chat.png)

**`/tools`** – built-in tools first, then the MCP servers with their tool
counts:

![/tools listing](docs/screenshots/tools.png)

**Direct tool call** – `/tools <server> <tool>` asks for one value per
parameter, then executes the tool and shows the result:

![Direct tool call with parameter prompts](docs/screenshots/tool-call.png)

**`/set`** – runtime overrides of the `LLAMA_TUI_*` settings and the
settings listing:

![/set settings listing](docs/screenshots/set.png)

**`/run` + `/queue`** – queued prompts, each running with a fresh context;
`/queue` lists the waiting ones (`/queue rm <n>` removes one):

![/run prompt queue and /queue listing](docs/screenshots/queue.png)

**`/help`** – the key and command overlay:

![/help overlay](docs/screenshots/help.png)

**`/save`** – exports the chat to `chats/<date>/`:

![/save export](docs/screenshots/save.png)

All screenshots are generated from real pty runs – against the mock
servers by default (`make screenshots`), or against a live llama-server
with `make screenshots-live` / `python3 test/tools/capture_screenshots.py
--live` (server URL via `LLAMA_LIVE_URL`, default `http://llama:8080`).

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
  (up to `LLAMA_TUI_MAX_TOOL_ROUNDS` rounds, default 300).
- **Client-side skills**: Claude-compatible skills (`.claude/skills/<name>/SKILL.md`
  with YAML frontmatter) in the current working directory are merged into the
  server's skills list result, and the read tool is answered from disk first –
  the server is only asked when the skill is not present locally. This applies
  both to tool calls made by the model and to the interactive `/tools <server>
  <tool>` path. Tool names may carry or omit the MCP server prefix (`skills_list`
  vs `list`) – the grouping already conveys the server, so both work.
- **Activity indicator**: while the LLM is working, the bottom stats line
  shows an animated spinner ("⠋ working") next to the performance stats –
  also while waiting for the first token.
- **Direct tool calls**: `/tools` lists the built-in tools (the ones the
  llama.cpp server offers without an MCP server, e.g. `read_file`,
  `edit_file`, `exec_shell_command`), then the MCP servers with their tool
  counts; `/tools <server>` lists a server's tools, and `/tools <server>
  <tool>` calls a tool directly – the client asks for one value per parameter
  (values are parsed as JSON when possible, otherwise taken as strings;
  `CTRL+C` cancels).
- **Live performance stats** (own thread, bottom bar):
  - while generating: the *current* tokens/s over a sliding ~1 s window
    (`live: …`) – it tracks the present speed, so it does not creep up when
    the server's rate changes (warm-up, reasoning → content transition),
  - after a turn: a summary of the turn's stream counters (`last: N tok ·
    X t/s · prompt P tok @ Y t/s`) from the `usage` chunk (`stream_options:
    include_usage`) and the `timings` object. All stats come from the
    OpenAI stream itself – no `/metrics` endpoint needed.
- **Scrollback buffer**: `PGUP`/`PGDN` scroll through the whole chat history;
  the buffer is bounded (`LLAMA_TUI_SCROLLBACK`, default 50000 lines) so long
  sessions do not grow without bound.
- **Long agentic sessions**: when the context window is exceeded (the last
  request used > 80% of `n_ctx`), old messages are dropped automatically
  (system prompt and recent messages are kept) so sessions can run for hours.
- **Project context** (`CLAUDE.md` / `AGENTS.md`): at startup both files are
  read from the working directory (if present) and injected as a leading
  system message – like Claude Code does with its `CLAUDE.md`. Each loaded
  file is announced with a local line (`Loaded CLAUDE.md (3.2 KB) from …`)
  that is never sent to the model. The context survives context trimming,
  `/run` fresh contexts and `/clear`. `LLAMA_TUI_CONTEXT_FILE` overrides the
  lookup with a single file (`/dev/null` disables the feature); files are
  capped at 64 KB each.
- **Prompt queue** (`/run`): queue several prompts at once (`/run <prompt>`
  per prompt). Each queued prompt runs as its own chat turn with a fresh
  context - the history is reset between prompts (a leading system message
  is kept) - so long agentic runs do not pollute each other. A multi-line
  paste queues one prompt per line (a leading `/run ` is optional on each
  line). `/queue` lists the waiting prompts, `/queue rm <n>` removes one,
  `CTRL+C` kills the whole queue and `/clear` clears history, queue and screen.
- **Chat export** (`/save`): saves the chat to `chats/<date>/` in the working
  directory (one folder per chat day). `/save` exports the whole conversation
  as markdown (role headers, tool calls and tool results included), `/save X`
  the last `X` messages and `/save X code` the last `X` code blocks found in
  the chat (extracted from fenced ``` regions). Every save writes one
  timestamped file (`chat-<hh-mm-ss>.md` / `code-<hh-mm-ss>.md`).
- **Performance display**:
  - `/props`: model path, build info, slots, `n_ctx`.
  - Throughput stats come exclusively from the OpenAI stream (`usage` and
    `timings` chunks) – the server does not need `--metrics`.

## Build

```sh
make            # both static binaries: llama-tui + llama-stats (default)
make release    # static + stripped (smaller)
make dynamic    # dynamically linked (for development only)
```

Requires only `g++` (C++17) and `make`. No other packages.

The default build is **statically linked** (`-static-pie`): the binary has
no runtime dependencies and therefore runs on any Linux distribution – not just
Alpine/musl. It is built against musl, which has no NSS modules, so
`getaddrinfo()` works even in a static binary (a known pitfall of statically
linked glibc binaries does not apply here). `-static-pie` keeps the binary
position-independent, so the kernel can still apply ASLR (a plain
`-static -no-pie` ELF is loaded at a fixed address). If your toolchain lacks
static-PIE support, fall back to the classic non-ASLR static ELF:

```sh
make STATIC_FLAGS="-static -no-pie"
```

Build hardening is **always on**, on top of whatever flags you pass:
`-fstack-protector-strong`, `-D_FORTIFY_SOURCE=2` and full RELRO
(`-Wl,-z,relro,-z,now`).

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
| `LLAMA_TUI_HTTP_TIMEOUT`    | `10`    | info fetch timeout in s (`/props`, `/v1/models`, `/tools`) |
| `LLAMA_TUI_TOOL_TIMEOUT`    | `120`   | tool execution timeout in s (`POST /tools`) |
| `LLAMA_TUI_MAX_TOOL_ROUNDS` | `300`   | tool-call rounds per chat turn         |
| `LLAMA_TUI_CONNECT_TIMEOUT` | `30`    | TCP connect timeout in s               |
| `LLAMA_TUI_SSE_TIMEOUT`     | `1800`  | overall deadline of one chat stream in s |
| `LLAMA_TUI_SCROLLBACK`      | `50000` | max chat lines kept in the scrollback (`0` = unlimited) |
| `LLAMA_TUI_CONTEXT_FILE`    | –       | load this file as project context instead of `CLAUDE.md` + `AGENTS.md` (`/dev/null` disables it) |

The server must be started with `--jinja` (for tool calls) and optionally
`--tools all`, e.g.:

```sh
llama-server -m model.gguf --jinja --tools all
```

## Usage

| Key / Command        | Action                                        |
|----------------------|-----------------------------------------------|
| `ENTER`              | send message                                  |
| `CTRL+C`             | abort the current processing and clear the `/run` queue |
| `CTRL+D`             | exit the app (when the input line is empty)   |
| `/quit`              | exit the app                                  |
| `←` / `→`            | move cursor in the input line                 |
| `↑` / `↓`            | previous/next input (history; `/commands` join it too, except `/set API_KEY=...`) |
| `HOME` / `END`, `CTRL+A` / `CTRL+E` | cursor to start/end of input |
| `CTRL+K` / `CTRL+U` / `CTRL+W` | delete to end / clear line / delete word |
| `DEL`                | delete codepoint at cursor                    |
| `PGUP` / `PGDN`      | scroll the chat back/forward                  |
| `/help`              | show help                                     |
| `/tools`             | list built-in tools, then the MCP servers with their tool counts |
| `/tools <server>`    | list all tools of that MCP server             |
| `/tools <server> <tool>` | call a tool directly; the client asks for the parameter values |
| `/props`             | show server properties                        |
| `/connect`           | (re)connect to the llama.cpp server           |
| `/connect <url>`     | (re)connect to a different server, e.g. `/connect http://host:8080` (a bare `host:port` gets `http://` prepended) |
| `/run <prompt>`      | queue a prompt; each queued prompt runs as its own chat turn with a fresh context (multi-line paste queues one prompt per line) |
| `/queue`             | list the queued prompts (`/queue rm <n>` removes one) |
| `/save`              | save the chat to `chats/<date>/` (`/save X`: last `X` messages, `/save X code`: last `X` code blocks, `/save code`: all code blocks) |
| `/set`               | list the current settings                     |
| `/set NAME=value`    | change a setting at runtime: `URL`, `API_KEY`, `HTTP_TIMEOUT`, `TOOL_TIMEOUT`, `MAX_TOOL_ROUNDS`, `CONNECT_TIMEOUT`, `SSE_TIMEOUT`, `SCROLLBACK` (case-insensitive, optional `LLAMA_TUI_` prefix; `URL` reconnects, `/set API_KEY=` stays out of the input history) |
| `/clear`             | delete chat history, `/run` queue and screen  |
| `/quit` `/q` `/exit` | exit the app                                  |

## Tests

Without a real llama-server everything can be tested with mocks. The whole
suite runs with a single command - it builds the binaries and runs every
suite (chat client **and** dashboard):

```sh
make test
```

The test tree is organised by concern:

```
test/
  run_tests.py        master runner (make test)
  framework.py        shared library: Server, TuiApp, Checks, live_url()
  tui_screen.py       terminal emulator for the chat-client tests
  term_emul.py        terminal emulator for the dashboard tests
  suites/
    tui/              llama-tui suites (chat client)
    stats/            llama-stats suites (dashboard)
  mocks/              mock llama-server implementations
  tools/              interactive debug helpers (capture_frame, live_perf_probe)
```

Each suite is **self-contained**: it starts the mock servers it needs on
free ports (via `framework.Server`) and tears them down afterwards, so there
is no global server management and no fixed-port juggling. Suites run as
separate processes (isolation) and exit non-zero when a check fails. Every
suite can also be run directly (`python3 test/suites/tui/tui_pty_test.py`).

The shared test framework lives in `test/framework.py`:

- `Server` - runs a mock server script (from `test/mocks/`) on a free port,
  waits until it is up (context manager, terminates it on exit).
- `TuiApp` - runs a TUI binary in a pty: `send()`/`send_line()`, `pump()`,
  `text`/`screen()`, `wait_for()`, `resize()`, and clean-up on exit.
- `Checks` - collects pass/fail results and prints a summary.
- `live_url()` - the live llama-server URL when reachable (else `None`).

### Live-server testing

When a real llama-server is reachable the suite **also** runs against it:
`suites/tui/live_server_test.py` checks connection, `/props` and one full
chat turn. It defaults to `http://llama:8080` and is skipped (not failed)
when no server is reachable, so `make test` stays green without one. Point
it elsewhere with `LLAMA_LIVE_URL`:

```sh
LLAMA_LIVE_URL=http://myhost:8080 make test
```

### Suites

| Suite | Covers |
|-------|--------|
| `suites/tui/tui_pty_test.py`        | basic chat, tools, props, stream stats, input editing |
| `suites/tui/tui_overflow_test.py`   | input/history visible when the chat overflows the screen |
| `suites/tui/tui_features_test.py`   | `/connect <url>`, activity spinner, live/engine perf stats, scrollback |
| `suites/tui/tui_edge_cases_test.py` | context trimming, tool-round limit, mid-stream drop, Ctrl+C mid-stream, resize, connection failure, env-var and `/connect` edge cases |
| `suites/tui/tui_scrollback_cap_test.py` | scrollback buffer stays bounded and the app survives heavy trimming |
| `suites/tui/tui_live_rate_test.py`  | live tokens/s tracks the present speed (reasoning → answer transition) |
| `suites/tui/tui_tools_format_test.py` | `/tools` output: descriptions cut to 2 lines, ellipsised, no dangling dash |
| `suites/tui/tui_tools_call_test.py` | `/tools` grouping (servers → tools) and direct tool calls with parameter prompts |
| `suites/tui/tui_tools_legacy_test.py` | `/tools` on older llama.cpp builds without the `mcp_server` field (servers derived from `<server>_<tool>` names) |
| `suites/tui/tui_skills_test.py` | client-side skills: `.claude/skills` merge into list result, read from disk first, server fallback |
| `suites/tui/tui_idle_silence_test.py` | idle rewrites no screen rows (selection-safe); busy streams do |
| `suites/tui/tui_set_test.py`        | `/set NAME=value`: confirmation, listing, prefix/case tolerance, validation |
| `suites/tui/tui_queue_test.py`      | `/run` prompt queue: fresh contexts, `/queue`, `/queue rm`, CTRL+C, `/clear` |
| `suites/tui/tui_save_test.py`       | `/save`: whole chat, last X messages, last X code blocks, `chats/<date>/` folder, argument validation |
| `suites/tui/live_server_test.py`    | connection, `/props` and a chat turn against a **real** server (skipped if unreachable) |
| `suites/tui/stress_pty_test.py`     | measures the render rate while streaming (informational) |
| `suites/stats/smoke_test.py`        | llama-stats CLI modes (`--plain`/`--json`/`--watch`), exit codes, edge cases |
| `suites/stats/live_stats_test.py`   | llama-stats live rate and `/slots` parsing (array + object `next_token`) |
| `suites/stats/stats_layout_test.py` | llama-stats TUI layout: no wrapping, sections, centered help box |
| `suites/stats/stats_pty_test.py`    | llama-stats TUI in a pty: alternate screen, keys, clean exit |

The mock servers (`test/mocks/*_server.py`) each take an optional port
argument and default to a fixed port, so they can also be started by hand for
interactive use:

```sh
python3 test/mocks/mock_server.py 8099 &   # general-purpose mock
LLAMA_TUI_URL=http://127.0.0.1:8099 ./llama-tui
```

## llama-stats dashboard

A lean, read-only **TUI dashboard** for `llama-server`, built from the same
project and sharing the `http`/`json` libraries – its own standalone static
binary. Unix philosophy: it does one thing – show what your server is doing –
and gets out of the way. It never mutates server state; every output mode is
pipe-friendly.

Data sources: `GET /health`, `/props`, `/slots`, `/metrics` (requires the
server's `--metrics`), `/lora-adapters`. `/props` and `/lora-adapters` rarely
change, so they are fetched once and cached; every poll only hits `/health`,
`/slots` and `/metrics`. Live token rates are computed from `/slots` samples,
so they work without `--metrics`.

Uptime: the **tool uptime** (exact - seconds since `llama-stats` started).
No estimates. Shown in the SERVER section and in the JSON snapshot
(`uptime.tool_sec`).

```sh
./llama-stats                            # TUI, default http://127.0.0.1:8080
./llama-stats http://llama-cpp:8080      # URL as argument
LLAMA_STATS_URL=http://host:8080 ./llama-stats
LLAMA_STATS_API_KEY=*** ./llama-stats
./llama-stats --help
```

Modes – the Unix part:

| Mode                        | Behavior                                              |
|-----------------------------|-------------------------------------------------------|
| *(default on a TTY)*        | full-screen TUI, polls every `--interval` seconds     |
| `--plain`                   | one plain-text snapshot, then exit                    |
| `--json`                    | one JSON snapshot, then exit (pipe into `jq`)         |
| `--watch`                   | plain-text snapshots every `--interval` (like `watch`) |
| *stdout not a TTY, no flag* | automatically behaves like `--plain`                  |

```sh
llama-stats --json | jq '.derived.live_tps'          # current generation rate
llama-stats --json | jq '.uptime'                    # exact tool uptime (uptime.tool_sec)
llama-stats --plain | grep throughput                # one-liner check
watch -n 2 llama-stats --plain --no-color            # classic watch loop
```

Options: `URL`/`--url`, `--interval S` (default 1.0), `--window S` (sliding
window for live rates, default 3.0), `--timeout S` (default 5), `--api-key-file
F` (read the bearer token from the first line of file `F`), `--no-color`. The
API key is taken from `--api-key-file` or the `LLAMA_STATS_API_KEY` environment
variable - never from `--api-key` on the command line, because argv is visible
to other local users via the process list. Exit status: `0` reachable,
`1` unreachable, `2` usage error. Keys in the TUI: `q`/Ctrl-C quit, `r` refresh,
`p` pause, `h`/`?` help.

## Structure

```
src/json.hpp      minimal JSON parser/serializer (header-only) - shared
src/http.hpp      HTTP/1.1 client over sockets (incl. chunked + SSE) - shared
src/http.cpp
src/main.cpp      llama-tui: TUI (rendering, input, chat/tool logic)
src/sanitize.hpp  terminal-escape sanitiser - shared by both binaries
src/skills.hpp    Claude-compatible skills: .claude/skills scan + frontmatter parse
src/stats_main.cpp llama-stats: dashboard entry point
src/prom.cpp/hpp  Prometheus text-format parser (llama-stats)
src/stats.cpp/hpp server/slot state collection (llama-stats)
src/render.cpp/hpp dashboard rendering (llama-stats)
src/tui.cpp/hpp   dashboard TUI loop (llama-stats)
test/             mock servers and tests
```

The `http`/`json` libraries exist exactly once and are linked into both
binaries.

## Notes

- Only `http://` is supported (no TLS). For HTTPS, put a local reverse proxy
  (e.g. caddy/nginx) in front.
- Secrets stay out of argv and the input history: `llama-stats` takes the API
  key from `--api-key-file` or `LLAMA_STATS_API_KEY` (never `--api-key` on the
  command line), and `/set API_KEY=...` is kept out of the input history so
  the up arrow cannot reveal it. Server output is sanitised (control/escape
  sequences stripped) identically in both binaries (`src/sanitize.hpp`).
- The `/tools` endpoint format follows the internal server documentation
  (`tools/server/README-dev.md` in the llama.cpp repo); this endpoint is
  unstable and may change.