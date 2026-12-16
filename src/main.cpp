// llama-tui: TUI chat client for llama.cpp (llama-server)
//
// - OpenAI-compatible chat completions (/v1/chat/completions, SSE streaming)
// - Tools are fetched from the server endpoint GET /tools and passed into the
//   chat request in OpenAI format (definition is already OAI-compatible).
// - Tool calls are executed via POST /tools (format see
//   tools/server/README-dev.md in the llama.cpp repo).
// - Skills: the client extends the server's skills_list result with the
//   Claude-compatible skills found in .claude/skills under the CWD, and
//   answers skills_read from the CWD first (server only as fallback).
// - Performance data: counters and timings from the OpenAI stream itself
//   (usage + timings chunks, requested via stream_options include_usage)
//   + /props. No /metrics dependency.
//
// No external dependencies: sockets, termios, ANSI escape codes.
//
// Threading model:
//   UI thread    - owns all UI state (g_lines, g_input, ...), renders, reads keys.
//   chat worker  - one chat turn (streaming + tool rounds); talks to the UI only
//                  through the event queue.
//   aux worker   - /connect, /tools, /props (so the UI never blocks).
// Shared state is protected by g_state_mtx (server info), g_msg_mtx (chat
// history) and g_q_mtx (event queue).

#include "json.hpp"
#include "http.hpp"
#include "sanitize.hpp"
#include "skills.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <clocale>
#include <csignal>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fcntl.h>
#include <functional>
#include <map>
#include <mutex>
#include <poll.h>
#include <string>
#include <thread>
#include <vector>

#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>
#include <wchar.h>

// ---------------------------------------------------------------- globals

// Server URL. Read by the UI, the chat worker, aux jobs and the perf thread;
// /connect <url> may change it at runtime, so every access goes through the
// accessors below.
static std::mutex g_url_mtx;
static std::string g_url = "http://127.0.0.1:8080";
static std::string get_url() {
    std::lock_guard<std::mutex> l(g_url_mtx);
    return g_url;
}
static void set_url(const std::string& u) {
    std::lock_guard<std::mutex> l(g_url_mtx);
    g_url = u;
}

// Server info: written by the connect job, read by the UI and the chat worker.
static std::mutex g_state_mtx;
static std::string g_model;                // full model ID for API requests
static std::string g_model_short;          // short name for display
static std::vector<mj::Value> g_tools;     // OpenAI tool definitions
static std::atomic<int> g_n_ctx{0};        // context window from /props (0 = unknown)
static std::atomic<bool> g_connected{false};
static std::atomic<bool> g_connecting{false};

// Chat history (OpenAI format). Only completed turns live here.
static std::mutex g_msg_mtx;
static std::vector<mj::Value> g_messages;

// Prompt queue for /run: each queued prompt runs as its own chat turn with a
// fresh context (the history is reset before the turn). CTRL+C and /clear
// kill the whole queue.
static std::mutex g_queue_mtx;
static std::deque<std::string> g_prompt_queue;
// Bumped by /clear; the chat worker stops its batch when it changes, so a
// cleared history is never written to by a turn that was already running.
static std::atomic<unsigned long long> g_clear_epoch{0};

static std::atomic<bool> g_busy{false};     // a chat turn is running
static std::atomic<bool> g_aux_busy{false}; // a background command is running
static std::atomic<bool> g_abort{false};
static volatile sig_atomic_t g_running = 1; // set by the signal handler
static volatile sig_atomic_t g_resized = 0;
static std::thread g_worker;
static std::thread g_aux;
static std::thread g_perf_thread;           // live performance stats thread

// Live generation stats (written by the chat worker, read by the perf thread).
static std::atomic<bool> g_generating{false};      // tokens are streaming right now
static std::atomic<unsigned long long> g_live_chunks{0}; // delta chunks this turn
static std::atomic<long long> g_live_start_ms{0};  // when the first chunk arrived

static long long now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

// Wake-up pipe: push_event() writes a byte so the UI loop's poll() returns
// immediately instead of waiting out its timeout. Keeps streaming latency low
// and lets the UI render at (almost) the speed tokens arrive.
static int g_wake_pipe[2] = {-1, -1};
static void wake_ui() {
    int fd = g_wake_pipe[1];
    if (fd >= 0) {
        char b = 1;
        ssize_t r = write(fd, &b, 1);
        (void)r;
    }
}
static void drain_wake_pipe() {
    if (g_wake_pipe[0] < 0) return;
    char buf[256];
    while (read(g_wake_pipe[0], buf, sizeof(buf)) > 0) {}
}

// Configurable limits/timeouts (from environment variables, overridable at
// runtime via /set). Atomic because the UI thread, chat worker, aux worker and
// perf thread read them while /set may update them. Defaults in parentheses.
static std::atomic<long> g_http_timeout{10};      // info fetches: /props, /v1/models, /tools (10 s)
static std::atomic<long> g_tool_timeout{120};     // tool execution via POST /tools (120 s)
static std::atomic<int> g_max_tool_rounds{300};    // tool-call rounds per chat turn (300)
static std::atomic<size_t> g_scrollback{50000};   // max chat lines kept in the scrollback (50000; 0 = unlimited)

// API key (from LLAMA_TUI_API_KEY, overridable via /set API_KEY=...). Mutex-
// protected because std::string is not atomic; auth_headers() reads it.
static std::mutex g_api_key_mtx;
static std::string g_api_key;

// Minimum time between two full redraws (frame pacing). Without it the UI
// would render once per token (250+ fps), flooding slow terminals.
static const int kMinFrameMs = 8;

// Read a positive integer from an environment variable; fall back to def.
static long env_long(const char* name, long def) {
    const char* v = std::getenv(name);
    if (!v || !*v) return def;
    char* end = nullptr;
    long n = std::strtol(v, &end, 10);
    if (end == v || *end != '\0' || n < 1) return def;
    return n;
}

struct Event {
    std::string kind; // delta|reasoning|line|tool|toolres|tool_prompt|done|error|info|status|perf|tick
    std::string text;
    int fg = 37;      // "line" only
    bool bold = false;
};
static std::mutex g_q_mtx;
static std::deque<Event> g_q;

static void push_event(Event e) {
    {
        std::lock_guard<std::mutex> l(g_q_mtx);
        g_q.push_back(std::move(e));
    }
    wake_ui();
}
static bool pop_event(Event& e) {
    std::lock_guard<std::mutex> l(g_q_mtx);
    if (g_q.empty()) return false;
    e = std::move(g_q.front());
    g_q.pop_front();
    return true;
}
static void push_line(const std::string& text, int fg = 37, bool bold = false) {
    push_event(Event{"line", text, fg, bold});
}

static HttpHeaderList auth_headers() {
    HttpHeaderList h;
    std::lock_guard<std::mutex> l(g_api_key_mtx);
    if (!g_api_key.empty()) h.push_back({"Authorization", std::string("Bearer ") + g_api_key});
    return h;
}

static bool is_aborted() { return g_abort.load(); }

// ---------------------------------------------------------------- UTF-8 / text helpers

static bool utf8_next(const std::string& s, size_t i, uint32_t& cp, size_t& len) {
    return mj::utf8_decode(s, i, cp, len); // invalid: cp = U+FFFD, len = 1
}

// Cut `s` to at most max_bytes without splitting a multibyte character.
static std::string utf8_truncate(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    size_t cut = max_bytes;
    while (cut > 0 && ((unsigned char)s[cut] & 0xC0) == 0x80) cut--;
    return s.substr(0, cut);
}

static std::string trim_ws(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace((unsigned char)s[b])) b++;
    while (e > b && std::isspace((unsigned char)s[e - 1])) e--;
    return s.substr(b, e - b);
}

// True when the command sets the API key ("/set API_KEY=...", any case and
// with an optional LLAMA_TUI_ prefix - the same normalisation handle_set uses).
// Such commands are kept out of the input history: otherwise the up-arrow
// would reveal the key on screen.
static bool sets_api_key(const std::string& text) {
    if (text.size() < 5 || text.compare(0, 5, "/set ") != 0) return false;
    std::string arg = trim_ws(text.substr(5));
    size_t eq = arg.find('=');
    if (eq == std::string::npos) return false;
    std::string name = trim_ws(arg.substr(0, eq));
    for (auto& c : name) c = (char)std::toupper((unsigned char)c);
    if (name.size() > 10 && name.compare(0, 10, "LLAMA_TUI_") == 0) name = name.substr(10);
    return name == "API_KEY";
}

// Rough width table, only used when wcwidth() has no answer (e.g. glibc in the
// "C" locale returns -1 for every non-ASCII character).
static int fallback_width(uint32_t cp) {
    if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x200B && cp <= 0x200F) ||
        (cp >= 0xFE00 && cp <= 0xFE0F) || (cp >= 0x20D0 && cp <= 0x20FF)) return 0;
    if ((cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0xA4CF) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE30 && cp <= 0xFE6F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1F64F) ||
        (cp >= 0x1F900 && cp <= 0x1F9FF) || (cp >= 0x20000 && cp <= 0x3FFFD)) return 2;
    return 1;
}

// Display width in terminal cells (emoji/CJK = 2, combining marks = 0).
// Important: the terminal counts cells, not codepoints - otherwise a line
// with emoji exceeds the width, wraps and corrupts the screen layout.
static int char_cells(uint32_t cp) {
    if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) return 0;
    if (cp < 0x7F) return 1;
    int w = wcwidth((wchar_t)cp);
    return w >= 0 ? w : fallback_width(cp);
}

static size_t cell_count(const std::string& s) {
    size_t cells = 0;
    for (size_t i = 0; i < s.size();) {
        uint32_t cp; size_t len;
        utf8_next(s, i, cp, len);
        cells += (size_t)char_cells(cp);
        i += len;
    }
    return cells;
}

// Truncate to max cell width; wide characters are never split
static std::string trunc_width(const std::string& s, size_t width) {
    if (cell_count(s) <= width) return s;
    std::string out;
    size_t cells = 0;
    for (size_t i = 0; i < s.size();) {
        uint32_t cp; size_t len;
        utf8_next(s, i, cp, len);
        size_t w = (size_t)char_cells(cp);
        if (cells + w > width) break;
        out.append(s, i, len);
        cells += w;
        i += len;
    }
    return out;
}

static std::string pad_width(const std::string& s, size_t width) {
    size_t n = cell_count(s);
    if (n >= width) return s;
    return s + std::string(width - n, ' ');
}

// The cells [start, start+count) of `s`. Characters are never split; if the
// first included character starts after `start`, the gap is filled with spaces
// so that columns stay aligned.
static std::string slice_cells(const std::string& s, size_t start, size_t count) {
    std::string out;
    size_t cum = 0;
    bool started = false;
    for (size_t i = 0; i < s.size();) {
        uint32_t cp; size_t len;
        utf8_next(s, i, cp, len);
        size_t w = (size_t)char_cells(cp);
        if (cum + w > start + count) break;
        if (cum >= start) {
            if (!started) {
                out.assign(cum - start, ' ');
                started = true;
            }
            out.append(s, i, len);
        }
        cum += w;
        i += len;
    }
    return out;
}

// Make untrusted text (model output, tool results, server strings) safe to
// print. The implementation is shared with llama-stats (sanitize.hpp) so both
// binaries strip terminal control sequences identically.
static std::string sanitize(const std::string& s) {
    return sanitize_text(s);
}

// Word wrap at spaces when possible, otherwise at the cell limit.
static void wrap_segment(const std::string& seg, size_t width, std::vector<std::string>& out) {
    std::string cur;
    size_t cells = 0;
    size_t brk = std::string::npos; // byte offset in cur just after the last space
    for (size_t i = 0; i < seg.size();) {
        uint32_t cp; size_t len;
        utf8_next(seg, i, cp, len);
        size_t w = (size_t)char_cells(cp);
        if (cp == ' ' && cells + w > width) { // a space that would overflow just ends the line
            out.push_back(cur);
            cur.clear();
            cells = 0;
            brk = std::string::npos;
            i += len;
            continue;
        }
        while (cells + w > width && !cur.empty()) {
            std::string line;
            if (brk != std::string::npos) {
                line = cur.substr(0, brk);
                while (!line.empty() && line.back() == ' ') line.pop_back();
            }
            if (!line.empty()) { // wrap at the last space
                std::string rest = cur.substr(brk);
                out.push_back(line);
                cur = rest;
                cells = cell_count(cur);
            } else {             // no usable space: hard break
                out.push_back(cur);
                cur.clear();
                cells = 0;
            }
            brk = std::string::npos;
        }
        cur.append(seg, i, len);
        cells += w;
        if (cp == ' ') brk = cur.size();
        i += len;
    }
    if (!cur.empty()) out.push_back(cur);
}

static std::vector<std::string> wrap_text(const std::string& text, size_t width) {
    std::vector<std::string> out;
    if (width == 0) width = 1;
    size_t start = 0;
    while (true) {
        size_t nl = text.find('\n', start);
        std::string seg = (nl == std::string::npos) ? text.substr(start)
        : text.substr(start, nl - start);
        if (cell_count(seg) <= width) out.push_back(seg);
        else wrap_segment(seg, width, out);
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    return out;
}

// ---------------------------------------------------------------- UI state

struct Line {
    std::string text;
    int fg = 37;
    bool bold = false;
    // wrap cache: re-wrapped only when the text grew or the width changed
    std::vector<std::string> wrapped{};
    int wrapped_w = -1;
    size_t wrapped_len = (size_t)-1;
};

static std::vector<Line> g_lines;
static size_t g_cur_line = std::string::npos;        // current streaming assistant line
static size_t g_cur_reason_line = std::string::npos; // current reasoning line
static std::string g_input;
static size_t g_input_pos = 0; // cursor position in g_input (byte offset, always on a codepoint boundary)
static std::vector<std::string> g_history;
static int g_hist_idx = -1; // -1 = new input
static std::string g_hist_tmp;
static std::string g_perf = "Performance: -";
static size_t g_scroll = 0;      // rows scrolled up from the bottom of the chat
static size_t g_last_total = 0;  // total wrapped rows at the last render
static bool g_clear_screen = false;
static long long g_last_render_ms = 0; // for frame pacing

static void add_line(const std::string& text, int fg = 37, bool bold = false) {
    g_lines.push_back({text, fg, bold});
    g_cur_line = std::string::npos;
    g_cur_reason_line = std::string::npos;
    // Scrollback buffer: keep at most g_scrollback lines so long sessions
    // (hours of agentic work) do not grow the buffer without bound.
    if (g_scrollback > 0 && g_lines.size() > g_scrollback) {
        size_t drop = g_lines.size() - g_scrollback;
        g_lines.erase(g_lines.begin(), g_lines.begin() + (long)drop);
        if (g_cur_line != std::string::npos) {
            g_cur_line = (g_cur_line >= drop) ? g_cur_line - drop : std::string::npos;
        }
        if (g_cur_reason_line != std::string::npos) {
            g_cur_reason_line = (g_cur_reason_line >= drop)
                ? g_cur_reason_line - drop : std::string::npos;
        }
        // The view is anchored relative to the bottom; dropping lines from the
        // top shifts it, so compensate to keep what is on screen stable.
        if (g_scroll >= drop) g_scroll -= drop;
        else g_scroll = 0;
        if (g_last_total >= drop) g_last_total -= drop;
        else g_last_total = 0;
    }
}

// ---------------------------------------------------------------- context files

// CLAUDE.md and AGENTS.md in the working directory are loaded at startup and
// injected as a leading system message (like Claude Code does with CLAUDE.md).
// LLAMA_TUI_CONTEXT_FILE overrides the lookup with a single file - e.g.
// /dev/null to disable the feature. Missing or empty files are skipped
// silently; each file is capped at kMaxContextBytes.
static const size_t kMaxContextBytes = 64 * 1024;
static std::string g_context_text; // combined system-message content ("" = none)

static bool read_text_file(const std::string& path, std::string& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    char buf[8192];
    size_t n;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) out.append(buf, n);
    std::fclose(f);
    return true;
}

static std::string fmt_size(size_t bytes) {
    char buf[32];
    if (bytes < 1024) snprintf(buf, sizeof(buf), "%zu B", bytes);
    else if (bytes < 1024 * 1024) snprintf(buf, sizeof(buf), "%.1f KB", bytes / 1024.0);
    else snprintf(buf, sizeof(buf), "%.1f MB", bytes / (1024.0 * 1024.0));
    return buf;
}

static mj::Value make_system(const std::string& text) {
    mj::Value sys = mj::mkObj();
    sys["role"] = mj::mkStr("system");
    sys["content"] = mj::mkStr(text);
    return sys;
}

// Reads the context files, shows one local line per loaded file (never sent
// to the model) and prepends the combined content as a single system message
// (one message, so context trimming keeps it: it only preserves g_messages[0]
// when that is a system message). /clear re-inserts it from g_context_text.
static void load_context_files() {
    std::vector<std::string> files;
    if (const char* cf = std::getenv("LLAMA_TUI_CONTEXT_FILE")) {
        files.push_back(cf);
    } else {
        files = {"CLAUDE.md", "AGENTS.md"};
    }
    char cwd[4096];
    if (!getcwd(cwd, sizeof(cwd))) cwd[0] = '\0';
    std::string combined;
    for (const std::string& name : files) {
        std::string text;
        if (!read_text_file(name, text)) continue;
        if (text.find_first_not_of(" \t\r\n") == std::string::npos) continue; // empty
        std::string shown = fmt_size(text.size());
        if (text.size() > kMaxContextBytes) {
            text.resize(kMaxContextBytes);
            text += "\n[... truncated ...]";
            shown += " truncated";
        }
        if (!combined.empty()) combined += "\n\n";
        combined += "# " + name + "\n\n" + text;
        std::string path = (name[0] == '/') ? name : (std::string(cwd) + "/" + name);
        add_line("Loaded " + name + " (" + shown + ") from " + path, 90);
    }
    if (combined.empty()) return;
    g_context_text = combined;
    std::lock_guard<std::mutex> l(g_msg_mtx);
    g_messages.insert(g_messages.begin(), make_system(g_context_text));
}

// Interactive tool-call prompt (/tools <server> <tool>): the UI thread asks
// for one value per tool parameter, then executes the tool via POST /tools.
// Only touched by the UI thread (apply_event / submit / handle_keys); an aux
// job hands the parameter schema over via a "tool_prompt" event.
struct ToolPrompt {
    bool active = false;
    std::string server, tool;
    std::vector<std::string> names, types, descs;
    std::vector<bool> required;
    mj::Value params = mj::mkObj(); // collected values, keyed by parameter name
    size_t idx = 0;                 // parameter currently being asked for
};
static ToolPrompt g_tool_prompt;

// Show the question line for the parameter the user is asked for next.
static void push_tool_prompt_line() {
    const ToolPrompt& tp = g_tool_prompt;
    if (tp.idx >= tp.names.size()) return;
    std::string line = "  " + tp.names[tp.idx] + " (" + tp.types[tp.idx] +
        (tp.required[tp.idx] ? ", required" : ", optional") + ")";
    if (!tp.descs[tp.idx].empty()) line += ": " + tp.descs[tp.idx];
    add_line(line, 36);
}

// ---------------------------------------------------------------- Terminal

struct TermiosGuard {
    termios orig;
    bool ok = false;
    TermiosGuard() {
        if (tcgetattr(STDIN_FILENO, &orig) == 0) {
            ok = true;
            termios t = orig;
            t.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
            t.c_iflag &= ~(IXON | ICRNL | INLCR);
            t.c_oflag &= ~OPOST; // we write \r\n explicitly; no ONLCR double CR
            t.c_cc[VMIN] = 0;
            t.c_cc[VTIME] = 0;
            tcsetattr(STDIN_FILENO, TCSANOW, &t);
        }
    }
    void restore() {
        if (ok) {
            tcsetattr(STDIN_FILENO, TCSANOW, &orig);
            ok = false;
        }
    }
    ~TermiosGuard() { restore(); }
};

static void on_signal(int) {
    g_running = 0;
}

static void on_winch(int) {
    g_resized = 1;
}

static void get_size(int& w, int& h) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        w = ws.ws_col;
        h = ws.ws_row;
    } else {
        w = 80;
        h = 24;
    }
}

struct Row {
    std::string text;
    int fg = 37;
    bool bold = false;
    bool dim = false;
    bool rev = false;
};

static std::string style_row(const Row& r, size_t w) {
    std::string t = pad_width(trunc_width(sanitize(r.text), w), w);
    std::string out;
    if (r.rev) out += "\x1b[7m";
    else if (r.dim) out += "\x1b[2m";
    else out += "\x1b[" + std::to_string(r.fg) + "m";
    if (r.bold) out += "\x1b[1m";
    out += t;
    out += "\x1b[0m";
    return out;
}

// Input line as shown on screen: a newline (multi-line paste) is drawn as a pilcrow.
static std::string input_display(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c == '\n') out += "\xC2\xB6";
        else out += c;
    }
    return out;
}

// Styled rows of the last frame, for diff rendering. Rewriting rows the
// user has selected makes the terminal drop the selection, so render() only
// emits rows whose content actually changed since the previous frame.
static std::vector<std::string> g_prev_frame;

static void render() {
    int w, h;
    get_size(w, h);
    if (h < 6) h = 6;
    if (w < 10) w = 10;

    std::vector<Row> rows;
    rows.reserve((size_t)h);

    // top status bar (compact: short model name, no duplicates)
    std::string model;
    size_t ntools;
    {
        std::lock_guard<std::mutex> l(g_state_mtx);
        model = g_model_short;
        ntools = g_tools.size();
    }
    std::string top = " llama-tui · " + (model.empty() ? std::string("-") : model) +
    " · " + std::to_string(ntools) + " tools";
    rows.push_back({top, 37, false, false, true});

    // chat area: exactly chat_h rows (top bar + chat + perf + input = h)
    const size_t chat_h = (size_t)(h - 3);
    size_t total = 0;
    for (auto& ln : g_lines) {
        if (ln.wrapped_w != w || ln.wrapped_len != ln.text.size()) {
            ln.wrapped = wrap_text(sanitize(ln.text), (size_t)w);
            ln.wrapped_w = w;
            ln.wrapped_len = ln.text.size();
        }
        total += ln.wrapped.size();
    }
    // keep the view anchored while scrolled up and new text arrives
    if (g_scroll > 0 && total > g_last_total) g_scroll += total - g_last_total;
    g_last_total = total;
    const size_t max_scroll = total > chat_h ? total - chat_h : 0;
    if (g_scroll > max_scroll) g_scroll = max_scroll;

    const size_t last = total - g_scroll;                    // exclusive
    const size_t first = last > chat_h ? last - chat_h : 0;  // inclusive
    std::vector<Row> vis;
    vis.reserve(chat_h);
    size_t idx = 0;
    for (const auto& ln : g_lines) {
        size_t n = ln.wrapped.size();
        if (idx + n > first && idx < last) {
            for (size_t k = 0; k < n; k++) {
                size_t gi = idx + k;
                if (gi >= first && gi < last) vis.push_back({ln.wrapped[k], ln.fg, ln.bold});
            }
        }
        idx += n;
        if (idx >= last) break;
    }
    // When the content overflows, the first/last visible row becomes a marker.
    // (An off-by-one here would push the input line past row h, and it would
    // never be rendered.)
    if (total > chat_h && !vis.empty()) {
        if (first > 0) vis.front() = Row{"  ... (older messages above)", 90, false, true, false};
        if (g_scroll > 0) vis.back() = Row{"  ... (newer messages below)", 90, false, true, false};
    }
    for (auto& r : vis) rows.push_back(std::move(r));
    // pad so that incl. perf and input line there are exactly h rows
    while ((int)rows.size() < h - 2) {
        rows.push_back(Row{"", 37, false, false, false});
    }

    // Bottom stats line: activity indicator + performance stats.
    // Activity indicator: while the LLM is working an animated spinner shows
    // here, so it is clearly visible that something is happening - also while
    // waiting for the first token (prompt processing): the perf thread pushes
    // "tick" events every 200 ms while busy, so the spinner keeps animating.
    std::string state;
    if (g_connecting.load()) {
        state = "connecting";
    } else if (g_busy.load()) {
        static const char* kSpinner[] = {
            "\xE2\xA0\x8B", "\xE2\xA0\x99", "\xE2\xA0\xB9", "\xE2\xA0\xB8",
            "\xE2\xA0\xBC", "\xE2\xA0\xB4", "\xE2\xA0\xA6", "\xE2\xA0\xA7"};
        state = std::string(kSpinner[(size_t)((now_ms() / 120) % 8)]) + " working";
    } else if (g_aux_busy.load()) {
        state = "busy";
    } else {
        state = g_connected.load() ? "ready" : "OFFLINE";
    }
    std::string bottom = state;
    if (g_perf != "Performance: -") bottom += " · " + g_perf;
    rows.push_back({bottom, 37, false, true, false});

    // input line: "> " + a window of the input around the cursor
    const size_t avail = (size_t)(w - 3); // text cells; leaves room for the cursor at the end
    std::string disp = input_display(g_input);
    size_t cursor_cells = cell_count(input_display(g_input.substr(0, g_input_pos)));
    size_t start = cursor_cells >= avail ? cursor_cells - avail + 1 : 0;
    rows.push_back({"> " + slice_cells(disp, start, avail), 32, false, false, false});

    // Diff render: position each row absolutely and only rewrite the rows
    // that changed. A full redraw every frame (the spinner ticks and perf
    // updates arrive several times a second) erases any mouse selection:
    // terminals clear the selection as soon as the cells under it change.
    std::vector<std::string> cur;
    cur.reserve(rows.size());
    for (size_t i = 0; i < rows.size() && (int)i < h; i++) {
        cur.push_back(style_row(rows[i], (size_t)w));
    }
    std::string out;
    if (g_clear_screen) {
        out += "\x1b[2J";
        g_clear_screen = false;
        g_prev_frame.clear();
    }
    for (size_t i = 0; i < cur.size(); i++) {
        if (i < g_prev_frame.size() && g_prev_frame[i] == cur[i]) continue;
        out += "\x1b[" + std::to_string(i + 1) + ";1H\x1b[2K" + cur[i];
    }
    // If the frame shrank (terminal got smaller), clear the leftover rows.
    if (g_prev_frame.size() > cur.size()) {
        out += "\x1b[" + std::to_string(cur.size() + 1) + ";1H\x1b[J";
    }
    g_prev_frame = std::move(cur);
    // "> " is 2 cells; cursor sits after prompt + visible input prefix
    int col = (int)(3 + (cursor_cells - start));
    if (col > w) col = w;
    out += "\x1b[" + std::to_string(h) + ";" + std::to_string(col) + "H\x1b[?25h";
    fwrite(out.data(), 1, out.size(), stdout);
    fflush(stdout);
}

// ---------------------------------------------------------------- connection

struct ServerInfo {
    std::string model, model_short, model_path, build_info;
    int n_ctx = 0;
    int total_slots = 0;
    std::vector<mj::Value> tools;
};

// Talks to the server only; touches no global state (runs on the aux thread).
static bool fetch_server_info(ServerInfo& si, std::string& err) {
    const std::string url = get_url();
    HttpResult r = http_request(url + "/props", "GET", "", auth_headers(), g_http_timeout, is_aborted, kHttpJsonBodyCap);
    if (!r.ok()) {
        err = r.error.empty() ? ("HTTP " + std::to_string(r.status)) : r.error;
        return false;
    }
    mj::Value p;
    try {
        p = mj::parse(r.body);
    } catch (...) {
        err = "Invalid JSON from /props";
        return false;
    }
    if (const mj::Value* v = p.find("model_path")) si.model_path = v->as_string();
    if (const mj::Value* v = p.find("build_info")) si.build_info = v->as_string();
    if (const mj::Value* v = p.find("total_slots")) si.total_slots = mj::clamp_i(v->as_number());
    if (const mj::Value* dgs = p.find("default_generation_settings")) {
        if (const mj::Value* nc = dgs->find("n_ctx")) si.n_ctx = mj::clamp_i(nc->as_number());
    }

    // model ID via /v1/models
    HttpResult m = http_request(url + "/v1/models", "GET", "", auth_headers(), g_http_timeout, is_aborted, kHttpJsonBodyCap);
    if (m.ok()) {
        try {
            mj::Value mv = mj::parse(m.body);
            // some servers return "data", others "models"
            const mj::Value* data = mv.find("data");
            if (!data) data = mv.find("models");
            if (data && data->is_array() && !data->arr.empty()) {
                const mj::Value& first = data->arr[0];
                for (const char* key : {"id", "name", "model"}) {
                    if (const mj::Value* id = first.find(key)) {
                        if (id->is_string() && !id->str.empty()) { si.model = id->str; break; }
                    }
                }
            }
        } catch (...) {}
    }
    if (si.model.empty() && !si.model_path.empty()) {
        size_t slash = si.model_path.find_last_of('/');
        si.model = (slash == std::string::npos) ? si.model_path : si.model_path.substr(slash + 1);
    }
    if (si.model.empty()) si.model = "default";
    {
        size_t slash = si.model.find_last_of('/');
        si.model_short = (slash == std::string::npos) ? si.model : si.model.substr(slash + 1);
        // drop the ".gguf" suffix for display
        const std::string suffix = ".gguf";
        if (si.model_short.size() > suffix.size() &&
            si.model_short.compare(si.model_short.size() - suffix.size(), suffix.size(), suffix) == 0) {
            si.model_short.erase(si.model_short.size() - suffix.size());
            }
    }

    // fetch tools from the server (GET /tools) and adopt them as OpenAI definitions
    HttpResult t = http_request(url + "/tools", "GET", "", auth_headers(), g_http_timeout, is_aborted, kHttpJsonBodyCap);
    if (t.ok()) {
        try {
            mj::Value tv = mj::parse(t.body);
            if (tv.is_array()) {
                for (const auto& e : tv.arr) {
                    const mj::Value* def = e.find("definition");
                    if (def && def->is_object()) si.tools.push_back(*def);
                }
            }
        } catch (...) {}
    }
    return true;
}

static void connect_job(bool startup) {
    ServerInfo si;
    std::string err;
    bool ok = fetch_server_info(si, err);
    {
        std::lock_guard<std::mutex> l(g_state_mtx);
        if (ok) {
            g_model = si.model;
            g_model_short = si.model_short;
            g_tools = si.tools;
            g_n_ctx = si.n_ctx;
        } else {
            g_model.clear();
            g_model_short.clear();
            g_tools.clear();
            g_n_ctx = 0;
        }
        g_connected = ok;
    }
    g_connecting = false;
    if (ok) {
        // model and tool count are already in the top bar -> only add the rest here
        push_line("Connected: " + get_url() +
        (!si.build_info.empty() ? (" · build " + si.build_info) : "") +
        " · " + std::to_string(si.total_slots) + " slots" +
        " · n_ctx " + std::to_string(si.n_ctx), 32);
        if (startup) push_line("/help for commands · ENTER send · CTRL+C abort · /quit exit", 90);
    } else {
        push_line("Connection failed: " + err, 31);
        if (startup) {
            push_line("Is llama-server running? Set the URL via LLAMA_TUI_URL, then /connect.", 90);
        }
    }
}

// ---------------------------------------------------------------- background jobs

static bool start_aux(std::function<void()> fn) {
    if (g_aux_busy.exchange(true)) return false;
    try {
        if (g_aux.joinable()) g_aux.join();
        g_aux = std::thread([fn]() {
            try { fn(); } catch (...) {}
            g_aux_busy = false;
        });
    } catch (...) {
        g_aux_busy = false;
        return false;
    }
    return true;
}

static void start_connect(bool startup) {
    if (g_busy.load()) {
        add_line("Busy - please wait for the current response.", 33);
        return;
    }
    g_connecting = true;
    if (!start_aux([startup] { connect_job(startup); })) {
        g_connecting = false;
        add_line("Another command is still running - please wait.", 33);
    }
}

// Render one tool entry: "  <name> [<type>] - <description>" with the
// description wrapped to at most two lines (hanging indent, ellipsis on cut).
static void push_tool_entry(const mj::Value& e, size_t w) {
    std::string name = e.find("tool") ? e.find("tool")->as_string() : "?";
    std::string type = e.find("type") ? e.find("type")->as_string() : "?";
    std::string desc;
    if (const mj::Value* def = e.find("definition")) {
        if (const mj::Value* fn = def->find("function")) {
            if (const mj::Value* d = fn->find("description")) desc = d->as_string();
        }
    }
    // Collapse runs of whitespace (newlines, tabs, multiple spaces)
    // into single spaces so the description wraps as one flowing text.
    std::string flat;
    flat.reserve(desc.size());
    bool space_pending = false;
    for (char c : desc) {
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
            if (!flat.empty()) space_pending = true;
        } else {
            if (space_pending) { flat += ' '; space_pending = false; }
            flat += c;
        }
    }
    std::string prefix = "  " + name + " [" + type + "]";
    if (flat.empty()) {
        push_line(prefix, 36);
        return;
    }
    prefix += " - ";
    const size_t prefix_len = (size_t)cell_count(prefix);
    // The description fills the rest of the first line; continuation
    // lines are indented to line up under it (hanging indent).
    const size_t desc_w = (w > prefix_len + 10) ? (w - prefix_len) : 10;
    std::vector<std::string> dlines = wrap_text(flat, desc_w);
    if (dlines.size() > 2) {
        // Keep at most two lines; mark the cut with an ellipsis.
        std::string l2 = dlines[1];
        while (!l2.empty() && l2.back() == ' ') l2.pop_back();
        if (cell_count(l2) + 1 > desc_w) l2 = trunc_width(l2, desc_w - 1);
        dlines.resize(2);
        dlines[1] = l2 + "\xE2\x80\xA6"; // …
    }
    push_line(prefix + dlines[0], 36);
    if (dlines.size() > 1 && !dlines[1].empty()) {
        push_line(std::string(prefix_len, ' ') + dlines[1], 36);
    }
}

static std::string tool_count_label(size_t n) {
    return std::to_string(n) + (n == 1 ? " tool" : " tools");
}

// The skills tools, with or without the "skills_" server prefix: some MCP
// servers name them "skills_list"/"skills_read", others just "list"/"read"
// (the prefix is then already carried by the server name).
static bool is_skills_list_tool(const std::string& tool) {
    return tool == "skills_list" || tool == "list";
}
static bool is_skills_read_tool(const std::string& tool) {
    return tool == "skills_read" || tool == "read";
}

// Execute a tool and return its result text. Skills are handled client-side
// (shared by the chat worker's tool loop and the interactive /tools path):
// the read tool is answered from .claude/skills in the CWD first and only
// falls back to the server when the skill is not present locally;
// the list tool is extended with the local skills after the server call.
// Everything else is a plain POST /tools.
static std::string call_tool(const std::string& url, const std::string& tool,
                             const mj::Value& params) {
    std::string result;
    bool local_hit = false;
    if (is_skills_read_tool(tool) && params.is_object()) {
        for (const char* key : {"name", "skill", "skill_name"}) {
            const mj::Value* v = params.find(key);
            if (v && v->is_string() && local_skills::valid_name(v->str)) {
                std::string content = local_skills::read_skill(v->str);
                if (!content.empty()) {
                    result = content;
                    local_hit = true;
                }
                break;
            }
        }
    }
    if (!local_hit) {
        mj::Value body = mj::mkObj();
        body["tool"] = mj::mkStr(tool);
        body["params"] = params;
        HttpResult r = http_request(url + "/tools", "POST", mj::dump(body),
                                    auth_headers(), g_tool_timeout, is_aborted, kHttpJsonBodyCap);
        if (r.ok()) {
            bool have_plain = false;
            try {
                mj::Value rv = mj::parse(r.body);
                const mj::Value* pt = rv.find("plain_text_response");
                if (pt && pt->is_string()) {
                    result = pt->str;
                    have_plain = true;
                }
            } catch (...) {}
            if (!have_plain) result = r.body;
        } else {
            result = "Tool call failed: HTTP " + std::to_string(r.status) +
                     (r.error.empty() ? "" : " " + r.error) +
                     (r.body.empty() ? "" : " - " + r.body);
        }
    }
    if (is_skills_list_tool(tool)) {
        std::string local = local_skills::list_section();
        if (!local.empty()) {
            if (!result.empty()) result += "\n\n";
            result += local;
        }
    }
    return result;
}

// Execute a tool directly (from /tools <server> <tool>) on the aux thread:
// same client-side skill handling as the chat worker, result shown like a
// tool-call result.
static void exec_manual_tool(const std::string& server, const std::string& tool,
                             const mj::Value& params) {
    push_line("Tool call: " + server + "." + tool + " " + mj::dump(params), 33, true);
    std::string result = call_tool(get_url(), tool, params);
    if (result.size() > 4000) {
        result = utf8_truncate(result, 4000) + " ... (truncated)";
    }
    push_line("  <- " + result, 35);
}

// ENTER while a tool call is being collected: take the typed value for the
// current parameter, then ask the next one - or execute when all are done.
static void tool_prompt_enter(const std::string& value) {
    ToolPrompt& tp = g_tool_prompt;
    const size_t i = tp.idx;
    if (value.empty()) {
        if (tp.required[i]) {
            add_line("  " + tp.names[i] + " is required - enter a value (CTRL+C cancels).", 31);
            return; // stay on this parameter
        }
        add_line("  " + tp.names[i] + " = (skipped)", 90);
    } else {
        // Values are parsed as JSON when possible (numbers, booleans, arrays,
        // objects); anything else is taken as a string.
        mj::Value v;
        bool parsed = false;
        try { v = mj::parse(value); parsed = true; } catch (...) {}
        if (!parsed) v = mj::mkStr(value);
        tp.params[tp.names[i]] = v;
        add_line("  " + tp.names[i] + " = " + mj::dump(v), 36);
    }
    g_input.clear();
    g_input_pos = 0;
    tp.idx++;
    if (tp.idx < tp.names.size()) {
        push_tool_prompt_line();
        return;
    }
    // All values collected: execute the tool on the aux thread.
    tp.active = false;
    std::string server = tp.server, tool = tp.tool;
    mj::Value params = tp.params;
    if (!start_aux([server, tool, params] { exec_manual_tool(server, tool, params); })) {
        add_line("Another command is still running - please wait.", 33);
    }
}

// /tools                 -> list the built-in tools (the ones the llama.cpp
//                           server offers without an MCP server, e.g.
//                           read_file, edit_file, exec_shell_command), then
//                           the MCP servers with their tool counts.
// /tools <server>        -> list all tools of that MCP server.
// /tools <server> <tool> -> call the tool directly: the parameter schema is
//                           handed to the UI thread, which asks for one value
//                           per parameter, then executes via POST /tools.
// Tools of type "mcp" (or with an "mcp_server" field) belong to an MCP
// server; everything else is built-in.

// The MCP server a tool belongs to, or "" for built-in server tools.
// Newer llama.cpp builds name it in the "mcp_server" field. Older builds
// only mark the tool as "type": "mcp" and name it "<server>_<tool>", so the
// server is derived from the name prefix up to the first underscore (that
// guess is wrong only when the server's own name contains an underscore -
// which is exactly why newer builds add the field).
static std::string mcp_server_of(const mj::Value& e) {
    if (const mj::Value* m = e.find("mcp_server")) {
        std::string ms = m->as_string();
        if (!ms.empty()) return ms;
    }
    std::string type = e.find("type") ? e.find("type")->as_string() : "";
    if (type != "mcp") return "";
    std::string name = e.find("tool") ? e.find("tool")->as_string() : "";
    size_t us = name.find('_');
    if (us != std::string::npos && us > 0) return name.substr(0, us);
    return "(unknown)"; // type "mcp" but no "<server>_<tool>" name to go by
}
static void job_tools(const std::string& server, const std::string& tool) {
    HttpResult r = http_request(get_url() + "/tools", "GET", "", auth_headers(), g_http_timeout, is_aborted, kHttpJsonBodyCap);
    if (!r.ok()) {
        push_line("/tools failed: " + (r.error.empty() ? std::to_string(r.status) : r.error), 31);
        return;
    }
    try {
        mj::Value v = mj::parse(r.body);
        if (!v.is_array() || v.arr.empty()) {
            push_line("No tools from server (start llama-server with --tools).", 33);
            return;
        }

        // Grouping level 1: the MCP servers (by "mcp_server" field, or derived
        // from the "<server>_<tool>" name on older servers). Tools that belong
        // to no MCP server are collected under "built-in".
        std::map<std::string, std::vector<const mj::Value*>> servers;
        std::vector<const mj::Value*> builtin;
        for (const auto& e : v.arr) {
            std::string ms = mcp_server_of(e);
            if (ms.empty()) builtin.push_back(&e);
            else servers[ms].push_back(&e);
        }

        if (server.empty()) {
            // Built-in tools first (the tools llama-server offers without any
            // MCP server), then the MCP servers with their tool counts.
            if (!builtin.empty()) {
                push_line("built-in (" + tool_count_label(builtin.size()) + "):", 33, true);
                int tw, th;
                get_size(tw, th);
                // Same minimum as render(), so the pre-wrapped lines are not
                // re-wrapped.
                const size_t w = (size_t)std::max(tw, 10);
                for (const mj::Value* e : builtin) push_tool_entry(*e, w);
            }
            push_line("MCP servers (" + std::to_string(servers.size()) + "):", 33, true);
            if (servers.empty()) push_line("  (none)", 90);
            for (const auto& g : servers) {
                push_line("  " + g.first + " (" + tool_count_label(g.second.size()) + ")" +
                          "  -  /tools " + g.first, 36);
            }
            return;
        }

        // Grouping level 2: all tools of one MCP server.
        const std::vector<const mj::Value*>* group = nullptr;
        if (server == "built-in") {
            group = &builtin;
        } else {
            auto it = servers.find(server);
            if (it != servers.end()) group = &it->second;
        }
        if (!group) {
            push_line("Unknown MCP server: " + server, 31);
            push_line("Available servers:", 33, true);
            for (const auto& g : servers) {
                push_line("  " + g.first + " (" + tool_count_label(g.second.size()) + ")", 36);
            }
            return;
        }

        if (tool.empty()) {
            push_line(server + " (" + tool_count_label(group->size()) + "):", 33, true);
            int tw, th;
            get_size(tw, th);
            // Same minimum as render(), so the pre-wrapped lines are not re-wrapped.
            const size_t w = (size_t)std::max(tw, 10);
            for (const mj::Value* e : *group) push_tool_entry(*e, w);
            return;
        }

        // Level 3: call the tool directly. Find it in the server's tools.
        // The MCP server grouping already conveys the server, so the
        // "<server>_" prefix in the tool name is redundant: accept both the
        // full ID ("lightpanda_goto") and the bare name behind the prefix
        // ("goto") - for every tool, not just skills.
        const mj::Value* entry = nullptr;
        const std::string prefix = server + "_";
        for (const auto& e : *group) {
            std::string name = e->find("tool") ? e->find("tool")->as_string() : std::string();
            if (name == tool ||
                (name.size() > prefix.size() &&
                 name.compare(0, prefix.size(), prefix) == 0 &&
                 name.substr(prefix.size()) == tool)) { entry = e; break; }
        }
        if (!entry) {
            push_line("Unknown tool: " + server + "." + tool, 31);
            push_line("Tools of " + server + ":", 33, true);
            for (const mj::Value* e : *group) {
                push_line("  " + (e->find("tool") ? e->find("tool")->as_string() : std::string("?")), 36);
            }
            return;
        }
        std::string tname = entry->find("tool") ? entry->find("tool")->as_string() : tool;

        // Parameter schema from the OpenAI definition (function.parameters).
        const mj::Value* params = nullptr;
        if (const mj::Value* def = entry->find("definition")) {
            if (const mj::Value* fn = def->find("function")) params = fn->find("parameters");
        }
        mj::Value pay = mj::mkObj();
        pay["server"] = mj::mkStr(server);
        pay["tool"] = mj::mkStr(tname);
        mj::Value parr = mj::mkArr();
        if (params) {
            std::vector<std::string> req;
            if (const mj::Value* rq = params->find("required")) {
                if (rq->is_array()) {
                    for (const auto& x : rq->arr) req.push_back(x.as_string());
                }
            }
            if (const mj::Value* props = params->find("properties")) {
                if (props->is_object()) {
                    for (const auto& kv : props->obj) {
                        mj::Value p = mj::mkObj();
                        p["name"] = mj::mkStr(kv.first);
                        std::string ty = "string";
                        if (const mj::Value* t = kv.second.find("type")) ty = t->as_string(ty);
                        p["type"] = mj::mkStr(ty);
                        std::string desc;
                        if (const mj::Value* d = kv.second.find("description")) desc = d->as_string();
                        p["desc"] = mj::mkStr(desc);
                        p["required"] = mj::mkBool(
                            std::find(req.begin(), req.end(), kv.first) != req.end());
                        parr.push(p);
                    }
                }
            }
        }
        pay["params"] = parr;

        if (parr.arr.empty()) {
            // No parameters: execute right away.
            exec_manual_tool(server, tname, mj::mkObj());
            return;
        }
        // Hand the schema to the UI thread, which asks for the values.
        push_event({"tool_prompt", mj::dump(pay)});
    } catch (...) {
        push_line("/tools: invalid JSON", 31);
    }
}

static void job_props() {
    HttpResult r = http_request(get_url() + "/props", "GET", "", auth_headers(), g_http_timeout, is_aborted, kHttpJsonBodyCap);
    if (!r.ok()) {
        push_line("/props failed: " + (r.error.empty() ? std::to_string(r.status) : r.error), 31);
        return;
    }
    try {
        mj::Value p = mj::parse(r.body);
        push_line("Server properties (/props):", 33, true);
        if (const mj::Value* v = p.find("model_path")) push_line("  Model: " + v->as_string(), 36);
        if (const mj::Value* v = p.find("build_info")) push_line("  Build: " + v->as_string(), 36);
        if (const mj::Value* v = p.find("total_slots"))
            push_line("  Slots: " + std::to_string(mj::clamp_i(v->as_number())), 36);
        if (const mj::Value* dgs = p.find("default_generation_settings")) {
            if (const mj::Value* nc = dgs->find("n_ctx"))
                push_line("  n_ctx: " + std::to_string(mj::clamp_i(nc->as_number())), 36);
        }
        if (const mj::Value* v = p.find("is_sleeping"))
            push_line(std::string("  sleeping: ") + (v->as_bool() ? "yes" : "no"), 36);
    } catch (...) {
        push_line("/props: invalid JSON", 31);
    }
}

// ---------------------------------------------------------------- perf thread

static std::atomic<bool> g_perf_busy{false};

// Runs in its own thread so the performance bar always shows live stats:
// - while generating: the *current* tokens/s, measured over a sliding ~1 s
//   window of the streamed chunks (no HTTP traffic, updated every 200 ms).
//   A window - not the average since the first token - so the number tracks
//   the present speed instead of creeping up whenever the server's rate
//   changes (warm-up, a reasoning -> content transition, tool-call gaps).
// - while idle: nothing to poll - the chat worker pushes a summary of the
//   last turn's stream counters ("last: …") when a turn ends, and that
//   stays on the bar. All stats come from the OpenAI stream itself.
// It also pushes a "tick" event while busy, so the activity spinner keeps
// animating even when no tokens arrive (e.g. during prompt processing).
static void perf_loop() {
    // Sliding window of (time_ms, chunks) samples for the live rate.
    std::deque<std::pair<long long, unsigned long long>> window;
    unsigned long long last_chunks = 0;
    // Only g_running stops this thread: Ctrl+C sets g_abort to cancel the
    // current turn, but the app keeps running and the perf bar must stay live.
    while (g_running) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        if (!g_running) break;

        // Reset the window when not generating, so a new turn starts fresh.
        if (!g_generating.load()) {
            window.clear();
            last_chunks = 0;
        }

        if (g_busy.load() || g_generating.load()) {
            push_event({"tick", ""}); // animate the spinner
            if (g_generating.load()) {
                unsigned long long chunks = g_live_chunks.load();
                long long now = now_ms();
                if (chunks < last_chunks) {
                    window.clear(); // the counter was reset (a new turn)
                }
                last_chunks = chunks;
                window.push_back({now, chunks});
                while (window.size() > 2 && now - window.front().first > 1000) {
                    window.pop_front();
                }
                if (window.size() >= 2) {
                    long long dt = now - window.front().first;
                    unsigned long long dc = chunks - window.front().second;
                    if (dt >= 200 && dc > 0) {
                        double rate = (double)dc * 1000.0 / (double)dt;
                        char buf[96];
                        snprintf(buf, sizeof(buf), "live: %.1f t/s (%llu tok)", rate, chunks);
                        push_event({"perf", buf});
                    }
                }
            }
        }
        // Idle: no polling. The bar keeps showing the last "live:" rate or
        // the "last: …" turn summary pushed by the chat worker.
    }
}

static void start_perf_thread() {
    g_perf_busy = true;
    try {
        g_perf_thread = std::thread([] {
            try { perf_loop(); } catch (...) {}
            g_perf_busy = false;
        });
    } catch (...) {
        g_perf_busy = false;
    }
}

// ---------------------------------------------------------------- chat worker

struct ToolCall {
    std::string id;
    std::string name;
    std::string args;
};

static mj::Value make_assistant(const std::string& text) {
    mj::Value am = mj::mkObj();
    am["role"] = mj::mkStr("assistant");
    am["content"] = mj::mkStr(text);
    return am;
}

// Long agentic sessions accumulate history until the context window is
// exceeded. When the last request used more than ~80% of n_ctx, old messages
// are dropped (a leading system message and the most recent ones are kept,
// within a budget of ~60% of the context). The cut point is always a user or
// plain assistant message, so tool_calls/tool-result pairs are never split
// and the history stays well-formed.
static void trim_history_if_needed(int prompt_n) {
    const int n_ctx = g_n_ctx.load();
    // 64-bit: n_ctx * 4 overflows int for n_ctx above ~536 million.
    if (n_ctx <= 0 || (long long)prompt_n * 5 <= (long long)n_ctx * 4) return; // below 80% of the window
    std::lock_guard<std::mutex> l(g_msg_mtx);
    if (g_messages.size() < 4) return; // nothing sensible to trim
    // budget in chars (~4 chars per token)
    const size_t budget = (size_t)n_ctx * 6 / 10 * 4;
    size_t start = 0;
    if (const mj::Value* r = g_messages[0].find("role")) {
        if (r->is_string() && r->str == "system") start = 1;
    }
    // walk back from the end, keeping messages while they fit the budget
    size_t chars = 0;
    size_t keep_from = g_messages.size();
    for (size_t i = g_messages.size(); i-- > start;) {
        const mj::Value& m = g_messages[i];
        size_t len = 0;
        if (const mj::Value* c = m.find("content")) {
            if (c->is_string()) len += c->str.size();
        }
        if (const mj::Value* rc = m.find("reasoning_content")) {
            if (rc->is_string()) len += rc->str.size();
        }
        if (const mj::Value* tc = m.find("tool_calls")) {
            if (tc->is_array()) len += mj::dump(*tc).size();
        }
        if (chars + len > budget && i < g_messages.size() - 1) {
            keep_from = i + 1;
            break;
        }
        chars += len;
        keep_from = i;
    }
    // never start the kept history with a tool result or with an assistant
    // message that has tool_calls (their results would be missing)
    while (keep_from < g_messages.size()) {
        const mj::Value& m = g_messages[keep_from];
        const mj::Value* r = m.find("role");
        std::string role = (r && r->is_string()) ? r->str : std::string();
        if (role == "user" || (role == "assistant" && !m.find("tool_calls"))) break;
        keep_from++;
    }
    if (keep_from <= start || keep_from >= g_messages.size()) return;
    std::vector<mj::Value> kept;
    if (start == 1) kept.push_back(g_messages[0]); // keep the system prompt
    kept.insert(kept.end(), g_messages.begin() + (long)keep_from, g_messages.end());
    size_t removed = g_messages.size() - kept.size();
    g_messages = std::move(kept);
    push_event({"info", "Context limit reached - dropped " + std::to_string(removed) +
        " older messages (" + std::to_string(g_messages.size()) + " kept)."});
}

static size_t queue_size() {
    std::lock_guard<std::mutex> l(g_queue_mtx);
    return g_prompt_queue.size();
}

static size_t clear_queue() {
    std::lock_guard<std::mutex> l(g_queue_mtx);
    size_t n = g_prompt_queue.size();
    g_prompt_queue.clear();
    return n;
}

// One chat turn: streams the current g_messages until the assistant answers
// without tool calls (or the round limit / abort is hit) and commits the turn
// to the history. The queue loop below calls this once per prompt.
static void run_chat_turn() {
    std::vector<mj::Value> msgs;
    {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        msgs = g_messages; // includes the user message that started this turn
    }
    const size_t base = msgs.size();
    bool completed = false;
    std::string fail_reason;
    int last_prompt_n = 0;

    // live stats for the perf thread
    g_generating = false;
    g_live_chunks = 0;

    // Stream-derived stats for this turn (perf bar idle display). Everything
    // comes from the OpenAI stream itself: the usage counters of the final
    // chunk (stream_options include_usage), the timings object and the
    // streamed chunks - no /metrics involved.
    long long turn_prompt_tokens = 0;      // usage.prompt_tokens
    long long turn_completion_tokens = 0;  // usage.completion_tokens
    unsigned long long turn_chunks = 0;    // streamed delta chunks (fallback count)
    long long turn_first_chunk_ms = 0;
    long long turn_last_chunk_ms = 0;
    double turn_pred_per_second = -1;      // timings.predicted_per_second, if sent
    double turn_prompt_per_second = -1;    // timings.prompt_per_second, if sent

    for (int round = 1; ; round++) {
        if (g_abort.load()) { fail_reason = "aborted"; break; }
        if (round > g_max_tool_rounds) {
            push_event({"info", "Tool round limit (" + std::to_string(g_max_tool_rounds) +
                ") reached - stopping."});
            // keep the history well-formed: it has to end with an assistant message
            msgs.push_back(make_assistant("(Stopped: tool round limit reached.)"));
            completed = true;
            break;
        }

        // snapshot of the server info for this round
        std::string model;
        std::vector<mj::Value> tools;
        std::string url = get_url();
        {
            std::lock_guard<std::mutex> l(g_state_mtx);
            model = g_model;
            tools = g_tools;
        }

        mj::Value req = mj::mkObj();
        req["model"] = mj::mkStr(model);
        mj::Value marr = mj::mkArr();
        for (const auto& m : msgs) marr.push(m);
        req["messages"] = marr;
        req["stream"] = mj::mkBool(true);
        // Ask for the usage counters in a final stream chunk.
        mj::Value so = mj::mkObj();
        so["include_usage"] = mj::mkBool(true);
        req["stream_options"] = so;
        if (!tools.empty()) {
            mj::Value tarr = mj::mkArr();
            for (const auto& t : tools) tarr.push(t);
            req["tools"] = tarr;
        }

        std::string content;
        std::string reasoning;
        std::vector<ToolCall> calls;
        mj::Value timings;
        std::string err;
        long status = 0;

        // counts every streamed chunk for the live tokens/s display and
        // tracks the turn's wall-clock window for the final summary
        auto note_chunk = [&]() {
            if (!g_generating.exchange(true)) {
                g_live_chunks = 0;
                g_live_start_ms = now_ms();
            }
            g_live_chunks.fetch_add(1);
            turn_chunks++;
            long long t = now_ms();
            if (turn_first_chunk_ms == 0) turn_first_chunk_ms = t;
            turn_last_chunk_ms = t;
        };

        bool ok = http_sse(url + "/v1/chat/completions", mj::dump(req), auth_headers(),
                           is_aborted,
                           [&](const std::string& payload) {
                               if (payload == "[DONE]") return;
                               mj::Value v;
                               try {
                                   v = mj::parse(payload);
                               } catch (...) {
                                   return;
                               }
                               // timings may also arrive in separate final chunks
                               if (const mj::Value* t = v.find("timings")) {
                                   if (!t->is_null()) timings = *t;
                               }
                               // usage counters arrive in a final chunk with
                               // empty choices (stream_options include_usage)
                               if (const mj::Value* u = v.find("usage")) {
                                   if (u->is_object()) {
                                       if (const mj::Value* pt = u->find("prompt_tokens")) {
                                           if (pt->is_number()) turn_prompt_tokens = mj::clamp_ll(pt->as_number());
                                       }
                                       if (const mj::Value* ct = u->find("completion_tokens")) {
                                           if (ct->is_number()) turn_completion_tokens = mj::clamp_ll(ct->as_number());
                                       }
                                   }
                               }
                               const mj::Value* ch = v.find("choices");
                               if (!ch || !ch->is_array() || ch->arr.empty()) return;
                               const mj::Value& c = ch->arr[0];
                               const mj::Value* d = c.find("delta");
                               if (!d) return;
                               if (const mj::Value* dc = d->find("content")) {
                                   if (dc->is_string() && !dc->str.empty()) {
                                       content += dc->str;
                                       note_chunk();
                                       push_event({"delta", dc->str});
                                   }
                               }
                               if (const mj::Value* rc = d->find("reasoning_content")) {
                                   if (rc->is_string() && !rc->str.empty()) {
                                       reasoning += rc->str;
                                       note_chunk();
                                       push_event({"reasoning", rc->str});
                                   }
                               }
                               if (const mj::Value* tcs = d->find("tool_calls")) {
                                   if (!tcs->is_array()) return;
                                   for (const auto& tc : tcs->arr) {
                                       int idx = 0;
                                       if (const mj::Value* ix = tc.find("index")) {
                                           idx = mj::clamp_i(ix->as_number());
                                       }
                                       if (idx < 0) idx = (int)calls.size();
                                       if (idx > 256) continue; // sanity limit
                                       while ((int)calls.size() <= idx) calls.emplace_back();
                                       ToolCall& slot = calls[(size_t)idx];
                                       if (const mj::Value* id = tc.find("id")) {
                                           if (id->is_string()) slot.id = id->str;
                                       }
                                       if (const mj::Value* fn = tc.find("function")) {
                                           if (const mj::Value* nm = fn->find("name")) {
                                               if (nm->is_string()) slot.name = nm->str;
                                           }
                                           if (const mj::Value* ar = fn->find("arguments")) {
                                               if (ar->is_string()) slot.args += ar->str;
                                           }
                                       }
                                   }
                               }
                           },
                           err, status);

        if (!ok) {
            fail_reason = g_abort.load() ? "aborted"
            : (err.empty() ? ("HTTP " + std::to_string(status)) : err);
            if (g_abort.load()) {
                push_event({"error", "Generation aborted."});
            } else {
                push_event({"error", "Request failed: " + fail_reason});
            }
            break;
        }
        if (g_abort.load()) { fail_reason = "aborted"; break; }

        // fill in missing ids/arguments
        for (size_t k = 0; k < calls.size(); k++) {
            if (calls[k].id.empty()) {
                calls[k].id = "call_" + std::to_string(round) + "_" + std::to_string(k);
            }
            if (calls[k].args.empty()) calls[k].args = "{}";
        }

        // assistant message into history
        mj::Value am = make_assistant(content);
        if (!reasoning.empty()) am["reasoning_content"] = mj::mkStr(reasoning);
        if (!calls.empty()) {
            mj::Value tca = mj::mkArr();
            for (const auto& tc : calls) {
                mj::Value e = mj::mkObj();
                e["id"] = mj::mkStr(tc.id);
                e["type"] = mj::mkStr("function");
                mj::Value fn = mj::mkObj();
                fn["name"] = mj::mkStr(tc.name);
                fn["arguments"] = mj::mkStr(tc.args);
                e["function"] = fn;
                tca.push(e);
            }
            am["tool_calls"] = tca;
        }
        msgs.push_back(am);

        if (!timings.is_null()) {
            if (const mj::Value* pn = timings.find("prompt_n")) {
                if (pn->is_number()) last_prompt_n = mj::clamp_i(pn->as_number());
            }
            if (const mj::Value* pps = timings.find("predicted_per_second")) {
                if (pps->is_number()) turn_pred_per_second = pps->as_number();
            }
            if (const mj::Value* prs = timings.find("prompt_per_second")) {
                if (prs->is_number()) turn_prompt_per_second = prs->as_number();
            }
        }

        if (calls.empty()) {
            completed = true;
            break;
        }

        // execute tools via POST /tools (no confirmation - by design)
        for (const auto& tc : calls) {
            push_event({"tool", tc.name + (tc.args == "{}" ? "" : " " + tc.args)});

            std::string result;
            mj::Value params;
            std::string perr;
            try {
                params = mj::parse(tc.args);
                if (!params.is_object()) perr = "arguments must be a JSON object";
            } catch (const std::exception& ex) {
                perr = ex.what();
            }
            if (!perr.empty()) {
                // let the model see the problem and retry instead of running with empty params
                result = "Error: invalid tool arguments (" + perr +
                "). Call the tool again with a valid JSON object.";
            } else {
                // Skills (skills_list/skills_read) are handled client-side
                // inside call_tool; everything else is a plain POST /tools.
                result = call_tool(url, tc.name, params);
            }
            if (result.size() > 4000) {
                result = utf8_truncate(result, 4000) + " ... (truncated)";
            }
            push_event({"toolres", result});

            mj::Value tm = mj::mkObj();
            tm["role"] = mj::mkStr("tool");
            tm["tool_call_id"] = mj::mkStr(tc.id);
            tm["content"] = mj::mkStr(result);
            msgs.push_back(tm);
        }
    }

    // Commit the turn to the history. The size check guards against /clear
    // having emptied the history underneath this turn (then the epoch check
    // in the queue loop stops the batch and the turn is simply dropped).
    {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        if ((completed || msgs.size() > base) && g_messages.size() >= base) {
            if (!completed) {
                // some rounds (with tool results) happened before the failure: keep them
                // and close the turn so the history stays well-formed
                msgs.push_back(make_assistant("[Generation interrupted: " + fail_reason + "]"));
            }
            g_messages.insert(g_messages.end(), msgs.begin() + (long)base, msgs.end());
        } else if (g_messages.size() == base && base > 0) {
            g_messages.pop_back(); // nothing was produced: drop the dangling user message
            if (!g_abort.load()) {
                push_event({"info", "Message not kept in history (press ↑ to edit and resend)."});
            }
        }
    }

    // keep long sessions within the context window
    if (last_prompt_n > 0) trim_history_if_needed(last_prompt_n);

    // Perf bar idle display: a summary of this turn, derived entirely from
    // the stream (usage counters, timings, chunk timing). Stays on the bar
    // until the next turn overwrites it.
    if (turn_chunks > 0 || turn_completion_tokens > 0) {
        long long tokens = (turn_completion_tokens > 0)
                         ? turn_completion_tokens : (long long)turn_chunks;
        double tps = turn_pred_per_second;
        if (tps <= 0 && turn_last_chunk_ms > turn_first_chunk_ms) {
            tps = (double)tokens * 1000.0 / (double)(turn_last_chunk_ms - turn_first_chunk_ms);
        }
        std::string s = "last: " + std::to_string(tokens) + " tok";
        if (tps > 0) {
            char buf[32];
            snprintf(buf, sizeof(buf), " · %.1f t/s", tps);
            s += buf;
        }
        if (turn_prompt_tokens > 0) {
            s += " · prompt " + std::to_string(turn_prompt_tokens);
            if (turn_prompt_per_second > 0) {
                char buf[32];
                snprintf(buf, sizeof(buf), " tok @ %.1f t/s", turn_prompt_per_second);
                s += buf;
            }
        }
        push_event({"perf", s});
    }
}

// The worker loop. A turn started by ENTER (queued == false) runs the current
// history first; a turn started by /run (queued == true) goes straight to the
// queue. After that, the queue is drained: every queued prompt starts a new
// chat - the history is reset (a leading system message is kept) so each
// prompt runs with a free context. The loop ends when the queue is empty,
// CTRL+C was pressed (the UI thread then kills the whole queue) or /clear
// reset everything (epoch change).
static void chat_worker_run(bool queued) {
    const unsigned long long epoch0 = g_clear_epoch.load();
    bool ran_any = false;

    // Plain message turn: the user message is already in g_messages.
    if (!queued) {
        {
            std::lock_guard<std::mutex> l(g_msg_mtx);
            if (g_messages.empty()) return;
        }
        run_chat_turn();
        ran_any = true;
        if (g_abort.load()) return;
        if (g_clear_epoch.load() != epoch0) return;
    }

    for (;;) {
        std::string next;
        {
            std::lock_guard<std::mutex> l(g_queue_mtx);
            if (g_prompt_queue.empty()) break;
            next = g_prompt_queue.front();
            g_prompt_queue.pop_front();
        }
        if (ran_any) push_event({"info", "── new chat (fresh context) ──"});
        {
            std::lock_guard<std::mutex> l(g_msg_mtx);
            // fresh context: drop everything, keep a leading system message
            mj::Value sys;
            bool have_sys = false;
            if (!g_messages.empty()) {
                const mj::Value* r = g_messages[0].find("role");
                if (r && r->is_string() && r->str == "system") {
                    sys = g_messages[0];
                    have_sys = true;
                }
            }
            g_messages.clear();
            if (have_sys) g_messages.push_back(sys);
            mj::Value msg = mj::mkObj();
            msg["role"] = mj::mkStr("user");
            msg["content"] = mj::mkStr(next);
            g_messages.push_back(msg);
        }
        push_event({"info", "You: " + next});
        run_chat_turn();
        ran_any = true;
        if (g_abort.load()) break;                  // CTRL+C killed the queue
        if (g_clear_epoch.load() != epoch0) break;  // /clear reset everything
    }
}

static void chat_worker(bool queued) {
    try {
        chat_worker_run(queued);
    } catch (const std::exception& ex) {
        push_event({"error", std::string("Internal error: ") + ex.what()});
    } catch (...) {
        push_event({"error", "Internal error"});
    }
    push_event({"done", ""});
    g_generating = false;
    g_busy = false;
    // Clear the abort flag once the turn is over (it was set by Ctrl+C), so
    // later commands and the next turn are not affected by it.
    g_abort = false;
}

// ---------------------------------------------------------------- help

struct HelpEntry {
    const char* key;
    const char* desc;
};

static const HelpEntry kHelpCommands[] = {
    {"/help",     "show help"},
    {"/tools",    "list MCP servers; /tools <server> <tool> calls a tool"},
    {"/props",    "show props"},
    {"/connect",  "reconnect, optionally to a new URL: /connect http://host:port"},
    {"/set",      "override a setting at runtime: /set MAX_TOOL_ROUNDS=123"},
    {"/run",      "queue a prompt: /run <prompt> (each runs in a fresh chat); a multi-line paste queues one prompt per line"},
    {"/queue",    "list queued prompts; /queue rm <n> removes one"},
    {"/save",     "save the chat to chats/<date>/ (/save X: last X messages, /save X code: last X code blocks)"},
    {"/clear",    "delete chat history, queue and screen"},
    {"/quit",     "exit the app"},
    {"//text",    "send a message that starts with a slash (\"/text\")"},
};

static const HelpEntry kHelpKeys[] = {
    {"ENTER",               "send message"},
    {"CTRL+C",              "abort the current processing and clear the queue"},
    {"CTRL+D",              "exit the app (when the input line is empty)"},
    {"←/→",                 "move cursor in the input line"},
    {"↑/↓",                 "previous/next input (history)"},
    {"HOME/END, CTRL+A/E",  "cursor to start/end of input"},
    {"CTRL+K/U/W",          "delete to end / clear line / delete word"},
    {"DEL",                 "delete codepoint at cursor"},
    {"PGUP/PGDN",           "scroll the chat"},
    {"CTRL+L",              "redraw the screen"},
    {"(paste)",             "multi-line paste stays one message (newline shown as ¶); a paste starting with /run queues one prompt per line"},
};

static std::string help_row(const HelpEntry& e) {
    return "  " + pad_width(e.key, 22) + e.desc;
}

// ---------------------------------------------------------------- commands

// Parse a /set value as a non-negative integer. Returns false if the value is
// not a plain integer (no trailing junk) or negative.
static bool parse_set_long(const std::string& s, long& out) {
    if (s.empty()) return false;
    const char* start = s.c_str();
    char* end = nullptr;
    long n = std::strtol(start, &end, 10);
    if (end == start || *end != '\0' || n < 0) return false;
    out = n;
    return true;
}

// Show all settings and their current values (used when /set has no argument).
static void show_settings() {
    add_line("Settings (change with /set NAME=value):", 33, true);
    add_line("  URL             = " + get_url(), 36);
    {
        std::lock_guard<std::mutex> l(g_api_key_mtx);
        add_line("  API_KEY         = " + (g_api_key.empty() ? std::string("(none)") : std::string("(set)")), 36);
    }
    add_line("  HTTP_TIMEOUT    = " + std::to_string(g_http_timeout.load()) + " s", 36);
    add_line("  TOOL_TIMEOUT    = " + std::to_string(g_tool_timeout.load()) + " s", 36);
    add_line("  MAX_TOOL_ROUNDS = " + std::to_string(g_max_tool_rounds.load()), 36);
    add_line("  CONNECT_TIMEOUT = " + std::to_string(http_connect_timeout()) + " s", 36);
    add_line("  SSE_TIMEOUT     = " + std::to_string(http_sse_deadline()) + " s", 36);
    add_line("  SCROLLBACK      = " + std::to_string(g_scrollback.load()) +
             (g_scrollback.load() == 0 ? " (unlimited)" : " lines"), 36);
}

// /set NAME=value - override a setting at runtime. NAME may carry the
// LLAMA_TUI_ prefix and is case-insensitive. Numeric settings take effect on
// the next use; URL reconnects; API_KEY applies to the next request.
static void handle_set(const std::string& arg) {
    if (arg.empty()) { show_settings(); return; }
    size_t eq = arg.find('=');
    if (eq == std::string::npos) {
        add_line("Usage: /set NAME=value (e.g. /set MAX_TOOL_ROUNDS=123)", 33);
        show_settings();
        return;
    }
    std::string name = trim_ws(arg.substr(0, eq));
    std::string value = trim_ws(arg.substr(eq + 1));
    // Normalize: uppercase, then drop an optional LLAMA_TUI_ prefix.
    for (auto& c : name) c = (char)std::toupper((unsigned char)c);
    if (name.size() > 10 && name.compare(0, 10, "LLAMA_TUI_") == 0) name = name.substr(10);

    if (name == "URL") {
        if (g_busy.load()) { add_line("Busy - please wait for the current response.", 33); return; }
        // Same normalization/validation as /connect.
        std::string url = value;
        if (url.compare(0, 7, "http://") != 0) url = "http://" + url;
        while (url.size() > 7 && url.back() == '/') url.pop_back();
        bool bad = url.size() <= 7;
        for (size_t i = 7; i < url.size() && !bad; i++) {
            unsigned char c = (unsigned char)url[i];
            if (c <= 0x20 || c == 0x7F) bad = true;
        }
        if (bad) { add_line("Invalid URL: " + value + " (only http:// is supported)", 31); return; }
        set_url(url);
        add_line("URL set to " + url, 32);
        add_line("Connecting to " + url + " ...", 90);
        start_connect(false);
        return;
    }
    if (name == "API_KEY") {
        std::lock_guard<std::mutex> l(g_api_key_mtx);
        g_api_key = value;
        add_line(value.empty() ? "API_KEY cleared" : "API_KEY set", 32);
        return;
    }

    bool numeric = (name == "HTTP_TIMEOUT" || name == "TOOL_TIMEOUT" || name == "MAX_TOOL_ROUNDS" ||
                    name == "CONNECT_TIMEOUT" || name == "SSE_TIMEOUT" || name == "SCROLLBACK");
    if (!numeric) { add_line("Unknown setting: " + name + " (see /help)", 31); return; }

    long min_val = (name == "SCROLLBACK") ? 0 : 1; // SCROLLBACK 0 = unlimited
    long n;
    if (!parse_set_long(value, n) || n < min_val) {
        add_line("Invalid value for " + name + ": '" + value + "' (expected a number >= " +
                 std::to_string(min_val) + ")", 31);
        return;
    }
    if (name == "HTTP_TIMEOUT") g_http_timeout = n;
    else if (name == "TOOL_TIMEOUT") g_tool_timeout = n;
    else if (name == "MAX_TOOL_ROUNDS") g_max_tool_rounds = (int)n;
    else if (name == "CONNECT_TIMEOUT") http_set_connect_timeout(n);
    else if (name == "SSE_TIMEOUT") http_set_sse_deadline(n);
    else if (name == "SCROLLBACK") g_scrollback = (size_t)n;
    add_line(name + " = " + std::to_string(n) +
             ((name == "SCROLLBACK" && n == 0) ? " (unlimited)" : ""), 32);
}

// ---------------------------------------------------------------- save

// /save exports the chat to chats/<date>/ in the working directory:
//   /save          the whole conversation
//   /save X        the last X messages
//   /save X code   the last X code blocks found in the conversation
// Messages are written as markdown (role headers, tool calls and tool
// results included); code blocks are extracted from fenced ``` regions.
// Saving is synchronous: it is local file I/O on a small snapshot of the
// history, no connection needed.

// Collect the fenced code blocks (``` ... ```) of a markdown text. `langs`
// and `codes` receive the language tag (possibly empty) and the block body,
// in order of appearance; an unterminated block at the end is ignored.
static void collect_code_blocks(const std::string& text,
                                std::vector<std::string>& langs,
                                std::vector<std::string>& codes) {
    bool in = false;
    std::string lang, cur;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = (nl == std::string::npos) ? text.substr(pos)
                                                     : text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string core = trim_ws(line);
        if (core.compare(0, 3, "```") == 0) {
            if (!in) {
                in = true;
                lang = trim_ws(core.substr(3));
                cur.clear();
            } else {
                langs.push_back(lang);
                codes.push_back(cur);
                in = false;
            }
        } else if (in) {
            cur += line;
            cur += '\n';
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
}

// One history message as markdown: a role header, the content, the tool
// calls (if any) and, for tool results, the call id. The reasoning content
// is not exported - it is internal scratch space, not part of the chat.
static std::string message_to_md(const mj::Value& m) {
    const mj::Value* r = m.find("role");
    std::string role = (r && r->is_string()) ? r->str : std::string("unknown");
    std::string out = "## " + role + "\n\n";
    if (const mj::Value* c = m.find("content")) {
        if (c->is_string()) out += c->str;
        out += "\n";
    }
    if (const mj::Value* tc = m.find("tool_calls")) {
        if (tc->is_array()) {
            for (const mj::Value& e : tc->arr) {
                std::string name, args;
                if (const mj::Value* fn = e.find("function")) {
                    if (const mj::Value* nm = fn->find("name")) {
                        if (nm->is_string()) name = nm->str;
                    }
                    if (const mj::Value* ar = fn->find("arguments")) {
                        if (ar->is_string()) args = ar->str;
                    }
                }
                out += "**tool call:** " + name + " " + args + "\n";
            }
        }
    }
    if (role == "tool") {
        if (const mj::Value* id = m.find("tool_call_id")) {
            if (id->is_string()) out += "(tool_call_id: " + id->str + ")\n";
        }
    }
    return out;
}

static void handle_save(const std::string& arg) {
    // ---- parse the argument: [X] [code], in any order, at most one of each
    long want = 0; // 0 = everything
    bool code_mode = false;
    std::string rest = trim_ws(arg);
    while (!rest.empty()) {
        size_t sp = rest.find(' ');
        std::string tok = (sp == std::string::npos) ? rest : trim_ws(rest.substr(0, sp));
        rest = (sp == std::string::npos) ? std::string() : trim_ws(rest.substr(sp + 1));
        if (tok == "code") {
            if (code_mode) { add_line("Usage: /save [X [code]]", 31); return; }
            code_mode = true;
            continue;
        }
        long n = 0;
        if (!parse_set_long(tok, n) || n < 1) {
            add_line("Usage: /save | /save X | /save X code  (X >= 1)", 31);
            return;
        }
        if (want != 0) { add_line("Usage: /save [X [code]]", 31); return; }
        want = n;
    }

    // ---- snapshot the conversation (a leading system message is not part
    // of the chat itself and is not saved)
    std::vector<mj::Value> conv;
    {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        size_t start = 0;
        if (!g_messages.empty()) {
            const mj::Value* r = g_messages[0].find("role");
            if (r && r->is_string() && r->str == "system") start = 1;
        }
        conv.assign(g_messages.begin() + (long)start, g_messages.end());
    }
    if (conv.empty()) {
        add_line("Nothing to save - the chat history is empty.", 31);
        return;
    }

    // ---- chats/<date>/ in the working directory (one folder per chat day)
    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    char datebuf[32], timebuf[32];
    strftime(datebuf, sizeof(datebuf), "%Y-%m-%d", &tmv);
    strftime(timebuf, sizeof(timebuf), "%H-%M-%S", &tmv);
    // chats/ (once) and chats/<date>/ (one folder per chat day)
    std::string dir = "chats/" + std::string(datebuf);
    const std::string dirs[2] = {"chats", dir};
    for (const std::string& d : dirs) {
        if (mkdir(d.c_str(), 0755) != 0 && errno != EEXIST) {
            add_line(std::string("Cannot create ") + d + ": " + std::strerror(errno), 31);
            return;
        }
    }

    if (code_mode) {
        // collect the code blocks of every message (with their roles)
        std::vector<std::string> langs, codes, roles;
        for (const mj::Value& m : conv) {
            const mj::Value* c = m.find("content");
            if (!c || !c->is_string()) continue;
            size_t before = codes.size();
            collect_code_blocks(c->str, langs, codes);
            const mj::Value* r = m.find("role");
            std::string role = (r && r->is_string()) ? r->str : std::string("unknown");
            // one role entry per block found in this message
            for (size_t k = before; k < codes.size(); k++) roles.push_back(role);
        }
        if (codes.empty()) {
            add_line("No code blocks found in the chat.", 31);
            return;
        }
        size_t take = want ? std::min((size_t)want, codes.size()) : codes.size();
        size_t first = codes.size() - take; // the last `take` blocks, in chat order
        std::string path = dir + "/code-" + timebuf + ".md";
        FILE* f = fopen(path.c_str(), "wb");
        if (!f) {
            add_line(std::string("Cannot write ") + path + ": " + std::strerror(errno), 31);
            return;
        }
        fprintf(f, "# Code blocks - %s %s\n\n", datebuf, timebuf);
        if (take < codes.size()) {
            fprintf(f, "(last %zu of %zu blocks in the chat)\n\n", take, codes.size());
        }
        for (size_t i = first; i < codes.size(); i++) {
            fprintf(f, "## %zu. %s\n\n", i - first + 1, roles[i].c_str());
            fprintf(f, "```%s\n%s```\n\n", langs[i].c_str(), codes[i].c_str());
        }
        fclose(f);
        add_line("Saved " + path + " (" + std::to_string(take) + " code block" +
                 (take == 1 ? "" : "s") + ")", 32);
        return;
    }

    // ---- message export: the last `want` messages (or all of them)
    size_t start = 0;
    if (want && (size_t)want < conv.size()) start = conv.size() - (size_t)want;
    std::string path = dir + "/chat-" + timebuf + ".md";
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) {
        add_line(std::string("Cannot write ") + path + ": " + std::strerror(errno), 31);
        return;
    }
    fprintf(f, "# Chat export - %s %s\n\n", datebuf, timebuf);
    if (start > 0) {
        fprintf(f, "(last %zu of %zu messages)\n\n", conv.size() - start, conv.size());
    }
    for (size_t i = start; i < conv.size(); i++) {
        fprintf(f, "%s\n", message_to_md(conv[i]).c_str());
    }
    fclose(f);
    add_line("Saved " + path + " (" + std::to_string(conv.size() - start) +
             " message" + (conv.size() - start == 1 ? "" : "s") + ")", 32);
}

static void run_aux_command(std::function<void()> job) {
    if (!g_connected.load()) {
        add_line("Not connected. Run /connect.", 31);
        return;
    }
    if (!start_aux(job)) add_line("Another command is still running - please wait.", 33);
}

static void run_command(const std::string& cmd) {
    if (cmd == "/help" || cmd == "/h") {
        add_line("Inside App:", 33, true);
        for (const auto& e : kHelpCommands) add_line(help_row(e), 36);
        add_line("", 37);
        add_line("Keys:", 33, true);
        for (const auto& e : kHelpKeys) add_line(help_row(e), 36);
        return;
    }
    if (cmd == "/quit" || cmd == "/q" || cmd == "/exit") {
        g_running = 0;
        return;
    }
    if (cmd == "/clear") {
        // Clear everything: screen, chat history and the /run prompt queue.
        // A running turn is aborted; the worker notices g_abort and the epoch
        // change and stops without committing to the cleared history.
        if (g_busy.load()) g_abort = true;
        g_clear_epoch.fetch_add(1);
        clear_queue();
        g_lines.clear();
        g_cur_line = std::string::npos;
        g_cur_reason_line = std::string::npos;
        g_scroll = 0;
        g_last_total = 0;
        {
            std::lock_guard<std::mutex> l(g_msg_mtx);
            g_messages.clear();
            // keep the project context (CLAUDE.md/AGENTS.md) across /clear
            if (!g_context_text.empty()) g_messages.push_back(make_system(g_context_text));
        }
        g_input.clear();
        g_input_pos = 0;
        return;
    }
    if (cmd == "/save" || cmd.compare(0, 6, "/save ") == 0) {
        handle_save((cmd.size() > 6) ? cmd.substr(6) : std::string());
        return;
    }
    if (cmd == "/run" || cmd.compare(0, 5, "/run ") == 0) {
        // /run <prompt>: queue one prompt. Each queued prompt runs as its own
        // chat turn with a fresh context (see chat_worker_run). If no turn is
        // running the worker starts immediately; otherwise the running worker
        // picks the prompt up when it becomes free.
        std::string arg = (cmd.size() > 5) ? trim_ws(cmd.substr(5)) : std::string();
        if (arg.empty()) {
            add_line("Usage: /run <prompt>", 31);
            return;
        }
        if (g_connecting.load()) {
            add_line("Connecting - please wait.", 33);
            return;
        }
        if (!g_connected.load()) {
            add_line("Not connected. Run /connect to (re)connect.", 31);
            return;
        }
        if (g_tool_prompt.active) {
            add_line("Already collecting values for " + g_tool_prompt.server + "." +
                     g_tool_prompt.tool + " (CTRL+C cancels).", 33);
            return;
        }
        {
            std::lock_guard<std::mutex> l(g_queue_mtx);
            g_prompt_queue.push_back(arg);
        }
        add_line("Queued (" + std::to_string(queue_size()) + "): " + arg, 33);
        if (!g_busy.load()) {
            g_scroll = 0;
            g_cur_line = std::string::npos;
            g_abort = false;
            // wait for the old worker to finish before assigning a new thread
            if (g_worker.joinable()) g_worker.join();
            g_busy = true;
            try {
                g_worker = std::thread(chat_worker, true);
            } catch (...) {
                g_busy = false;
                add_line("Error: could not start worker thread.", 31);
            }
        }
        return;
    }
    if (cmd == "/queue" || cmd.compare(0, 7, "/queue ") == 0) {
        // /queue        -> list the queued prompts
        // /queue rm <n> -> remove queued prompt number n (1-based)
        std::string arg = (cmd.size() > 7) ? trim_ws(cmd.substr(7)) : std::string();
        if (arg.empty()) {
            std::lock_guard<std::mutex> l(g_queue_mtx);
            if (g_prompt_queue.empty()) {
                add_line("Queue is empty.", 33);
                return;
            }
            add_line("Queued prompts:", 33, true);
            int i = 1;
            for (const auto& p : g_prompt_queue) {
                add_line("  " + std::to_string(i++) + ". " + p, 36);
            }
            add_line("Remove one: /queue rm <n>", 90);
            return;
        }
        if (arg == "rm" || arg.compare(0, 3, "rm ") == 0) {
            std::string num = (arg.size() > 3) ? trim_ws(arg.substr(3)) : std::string();
            bool ok = !num.empty();
            for (char ch : num) {
                if (ch < '0' || ch > '9') { ok = false; break; }
            }
            if (!ok) {
                add_line("Usage: /queue rm <n>  (n is the number shown by /queue)", 31);
                return;
            }
            long n = std::atol(num.c_str());
            std::lock_guard<std::mutex> l(g_queue_mtx);
            if (n < 1 || (size_t)n > g_prompt_queue.size()) {
                add_line("No prompt " + std::to_string(n) + " in the queue (" +
                         std::to_string(g_prompt_queue.size()) + " queued).", 31);
                return;
            }
            std::string removed = g_prompt_queue[(size_t)n - 1];
            g_prompt_queue.erase(g_prompt_queue.begin() + (n - 1));
            add_line("Removed: " + removed, 32);
            return;
        }
        add_line("Usage: /queue | /queue rm <n>", 31);
        return;
    }
    if (cmd == "/set" || cmd.compare(0, 5, "/set ") == 0) {
        std::string arg = (cmd.size() > 5) ? trim_ws(cmd.substr(5)) : std::string();
        handle_set(arg);
        return;
    }
    if (cmd == "/tools" || cmd.compare(0, 7, "/tools ") == 0) {
        // /tools                 -> list the MCP servers with tool counts
        // /tools <server>        -> list the tools of that MCP server
        // /tools <server> <tool> -> call the tool directly (the client then
        //                           asks for the parameter values). The last
        //                           token is the tool name, everything before
        //                           it the server name (which may contain
        //                           spaces).
        std::string arg = (cmd.size() > 7) ? trim_ws(cmd.substr(7)) : std::string();
        std::string server = arg, tool;
        size_t sp = arg.find_last_of(' ');
        if (sp != std::string::npos) {
            server = trim_ws(arg.substr(0, sp));
            tool = trim_ws(arg.substr(sp + 1));
        }
        if (g_tool_prompt.active) {
            add_line("Already collecting values for " + g_tool_prompt.server + "." +
                     g_tool_prompt.tool + " (CTRL+C cancels).", 33);
            return;
        }
        run_aux_command([server, tool] { job_tools(server, tool); });
        return;
    }
    if (cmd == "/props") { run_aux_command(job_props); return; }
    if (cmd == "/connect" || cmd.compare(0, 9, "/connect ") == 0) {
        // /connect            -> reconnect to the current URL
        // /connect <url>      -> reconnect to a different server
        if (g_busy.load()) {
            add_line("Busy - please wait for the current response.", 33);
            return;
        }
        std::string arg = (cmd.size() > 9) ? trim_ws(cmd.substr(9)) : std::string();
        if (!arg.empty()) {
            // be lenient: a bare "host:port" gets the http:// scheme
            if (arg.compare(0, 7, "http://") != 0) arg = "http://" + arg;
            while (arg.size() > 7 && arg.back() == '/') arg.pop_back();
            // same basic rules as the HTTP client: no whitespace/control chars,
            // non-empty host
            bool bad = arg.size() <= 7;
            for (size_t i = 7; i < arg.size() && !bad; i++) {
                unsigned char c = (unsigned char)arg[i];
                if (c <= 0x20 || c == 0x7F) bad = true;
            }
            if (bad) {
                add_line("Invalid URL: " + arg + " (only http:// is supported)", 31);
                return;
            }
            set_url(arg);
            add_line("Connecting to " + arg + " ...", 90);
        }
        start_connect(false);
        return;
    }
    add_line("Unknown command: " + cmd + " (/help for help)", 31);
}

// ---------------------------------------------------------------- input

static void hist_prev() {
    if (g_history.empty()) return;
    if (g_hist_idx < 0) {
        g_hist_tmp = g_input;
        g_hist_idx = (int)g_history.size() - 1;
    } else if (g_hist_idx > 0) {
        g_hist_idx--;
    } else {
        return;
    }
    g_input = g_history[(size_t)g_hist_idx];
    g_input_pos = g_input.size();
}

static void hist_next() {
    if (g_history.empty() || g_hist_idx < 0) return;
    if (g_hist_idx < (int)g_history.size() - 1) {
        g_hist_idx++;
        g_input = g_history[(size_t)g_hist_idx];
        g_input_pos = g_input.size();
    } else {
        g_hist_idx = -1;
        g_input = g_hist_tmp;
        g_input_pos = g_input.size();
    }
}

static void submit() {
    std::string text = trim_ws(g_input);
    // While a tool call is being collected, ENTER feeds the current parameter
    // (an empty value skips optional parameters; required ones must be filled).
    if (g_tool_prompt.active) {
        tool_prompt_enter(text);
        return;
    }
    if (text.empty()) {
        g_input.clear();
        g_input_pos = 0;
        return;
    }

    // Multi-line paste starting with /run: each line is its own command, so
    // one paste queues many prompts at once (instead of one big message).
    // Lines may carry their own "/run " prefix or be bare prompts.
    if (text.size() > 4 && text.compare(0, 4, "/run") == 0 &&
        (text[4] == ' ' || text[4] == '\n') && text.find('\n') != std::string::npos) {
        if (g_connecting.load()) { add_line("Connecting - please wait.", 33); return; }
        if (!g_connected.load()) {
            add_line("Not connected. Run /connect to (re)connect.", 31);
            return;
        }
        if (g_tool_prompt.active) {
            add_line("Already collecting values for " + g_tool_prompt.server + "." +
                     g_tool_prompt.tool + " (CTRL+C cancels).", 33);
            return;
        }
        std::vector<std::string> lines;
        size_t start = 0;
        while (true) {
            size_t nl = text.find('\n', start);
            if (nl == std::string::npos) {
                lines.push_back(text.substr(start));
                break;
            }
            lines.push_back(text.substr(start, nl - start));
            start = nl + 1;
        }
        for (const std::string& raw : lines) {
            std::string line = trim_ws(raw);
            if (line.empty() || line == "/run") continue; // nothing to queue
            std::string prompt = (line.compare(0, 5, "/run ") == 0)
                ? trim_ws(line.substr(5)) : line;
            if (prompt.empty()) continue;
            if (g_history.empty() || g_history.back() != "/run " + prompt)
                g_history.push_back("/run " + prompt);
            run_command("/run " + prompt);
        }
        g_input.clear();
        g_input_pos = 0;
        g_hist_idx = -1;
        return;
    }

    // "/command" runs a command; "//text" sends "/text" as a normal message
    bool is_command = text[0] == '/' && !(text.size() >= 2 && text[1] == '/');
    if (is_command) {
        // Commands join the input history too, so ↑/↓ cycles through them.
        // Exception: /set API_KEY=... stays out of the history so the up-arrow
        // cannot reveal the key on screen.
        if (!sets_api_key(text) && (g_history.empty() || g_history.back() != text))
            g_history.push_back(text);
        g_input.clear();
        g_input_pos = 0;
        g_hist_idx = -1;
        run_command(text);
        return;
    }
    if (text[0] == '/') text.erase(0, 1);

    // In the cases below the input stays in the line, so nothing typed is lost.
    if (g_connecting.load()) {
        add_line("Connecting - please wait.", 33);
        return;
    }
    if (!g_connected.load()) {
        add_line("Not connected. Run /connect to (re)connect.", 31);
        return;
    }
    if (g_busy.load()) {
        add_line("Busy - please wait for the current response.", 33);
        return;
    }

    g_input.clear();
    g_input_pos = 0;
    g_hist_idx = -1;
    if (g_history.empty() || g_history.back() != text) g_history.push_back(text);
    add_line("You: " + text, 36, true);
    mj::Value msg = mj::mkObj();
    msg["role"] = mj::mkStr("user");
    msg["content"] = mj::mkStr(text);
    {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        g_messages.push_back(msg);
    }

    g_scroll = 0; // jump to the bottom
    g_cur_line = std::string::npos;
    g_abort = false;
    // wait for the old worker to finish before assigning a new thread
    // (assigning to a joinable thread would otherwise trigger terminate/abort)
    if (g_worker.joinable()) g_worker.join();
    g_busy = true;
    try {
        g_worker = std::thread(chat_worker, false);
    } catch (...) {
        g_busy = false;
        std::lock_guard<std::mutex> l(g_msg_mtx);
        if (!g_messages.empty()) g_messages.pop_back();
        add_line("Error: could not start worker thread.", 31);
    }
}

// Cursor movement within g_input (byte offset, always at a codepoint boundary)
static void cur_left() {
    if (g_input_pos == 0) return;
    size_t pos = g_input_pos - 1;
    while (pos > 0 && ((unsigned char)g_input[pos] & 0xC0) == 0x80) pos--;
    g_input_pos = pos;
}

static void cur_right() {
    if (g_input_pos >= g_input.size()) return;
    size_t pos = g_input_pos + 1; // next codepoint, then jump to its boundary
    while (pos < g_input.size() && ((unsigned char)g_input[pos] & 0xC0) == 0x80) pos++;
    g_input_pos = pos;
}

static void cur_home() { g_input_pos = 0; }
static void cur_end() { g_input_pos = g_input.size(); }

static void delete_at_cursor() {
    if (g_input_pos >= g_input.size()) return;
    size_t len = 1;
    while (g_input_pos + len < g_input.size() &&
        ((unsigned char)g_input[g_input_pos + len] & 0xC0) == 0x80) len++;
    g_input.erase(g_input_pos, len);
}

static void delete_word_left() {
    if (g_input_pos == 0) return;
    size_t end = g_input_pos;
    size_t pos = end;
    while (pos > 0 && g_input[pos - 1] == ' ') pos--; // trailing spaces
    while (pos > 0 && g_input[pos - 1] != ' ') pos--; // word
    g_input.erase(pos, end - pos);
    g_input_pos = pos;
}

static void insert_bytes(const std::string& s) {
    g_input.insert(g_input_pos, s);
    g_input_pos += s.size();
}

static void scroll_page(bool up) {
    int w, h;
    get_size(w, h);
    size_t page = (size_t)std::max(1, h - 4);
    if (up) g_scroll += page;                                  // clamped in render()
    else g_scroll = g_scroll > page ? g_scroll - page : 0;
}

static void handle_csi(const std::string& params, char fin) {
    switch (fin) {
        case 'A': hist_prev(); break;
        case 'B': hist_next(); break;
        case 'C': cur_right(); break;
        case 'D': cur_left(); break;
        case 'H': cur_home(); break;
        case 'F': cur_end(); break;
        case '~': {
            int n = std::atoi(params.c_str()); // "3" or "3;5"
            if (n == 1 || n == 7) cur_home();
            else if (n == 4 || n == 8) cur_end();
            else if (n == 3) delete_at_cursor();
            else if (n == 5) scroll_page(true);
            else if (n == 6) scroll_page(false);
            break;
        }
        default: break;
    }
}

static bool g_in_paste = false;     // inside a bracketed paste (ESC[200~ ... ESC[201~)
static std::string g_key_pending;   // incomplete escape sequence carried over to the next read()

static void handle_keys(const std::string& incoming) {
    static const std::string kPasteEnd = "\x1b[201~";
    std::string data = g_key_pending + incoming;
    g_key_pending.clear();
    // Set once the paste-end marker has been seen in this read. A pasted text
    // can contain a literal ESC[201~, which ends paste mode early and is
    // indistinguishable from the real marker. Everything after it in the same
    // read is then untrusted: control keys (Enter, Ctrl+U, Ctrl+D, ...) are
    // ignored so copied web text cannot run commands or clear/exit the line.
    // Printable bytes still land in the input line, where they are visible.
    // Multi-line /run pastes are unaffected: their newlines arrive before the
    // end marker, and the submitting ENTER is a later read.
    bool after_paste_end = false;

    for (size_t i = 0; i < data.size(); i++) {
        unsigned char c = (unsigned char)data[i];

        if (g_in_paste) {
            if (c == 3) { // Ctrl+C: abort the current processing (don't exit)
                if (g_busy.load()) {
                    g_abort = true;
                    clear_queue(); // kill the whole /run queue
                }
                continue;
            }
            if (c == 27) {
                size_t rem = data.size() - i;
                if (rem < kPasteEnd.size() && kPasteEnd.compare(0, rem, data, i, rem) == 0) {
                    g_key_pending = data.substr(i); // end marker split across reads
                    return;
                }
                if (data.compare(i, kPasteEnd.size(), kPasteEnd) == 0) {
                    g_in_paste = false;
                    after_paste_end = true;
                    i += kPasteEnd.size() - 1;
                }
                continue; // any other ESC inside a paste is dropped
            }
            if (c == '\r') {
                insert_bytes("\n");
                if (i + 1 < data.size() && data[i + 1] == '\n') i++;
            } else if (c == '\n') {
                insert_bytes("\n");
            } else if (c == '\t') {
                insert_bytes("    ");
            } else if (c >= 32 && c != 127) {
                insert_bytes(std::string(1, (char)c));
            }
            continue;
        }

        // After a paste-end marker in this read: drop control keys (Enter,
        // Ctrl+U/D/W/..., ESC sequences, DEL) so an injected marker cannot turn
        // the rest of the pasted text into typed commands.
        if (after_paste_end && (c < 32 || c == 127)) continue;

        if (c == 27) { // ESC: CSI / SS3 sequences (arrows, Home/End, Delete, ...)
            if (i + 1 >= data.size()) { // lone ESC or the start of a split sequence
                g_key_pending = data.substr(i);
                return;
            }
            if (data[i + 1] == '[') {
                size_t j = i + 2;
                size_t pstart = j;
                while (j < data.size() && data[j] >= 0x30 && data[j] <= 0x3F) j++; // parameter bytes
                std::string params = data.substr(pstart, j - pstart);
                while (j < data.size() && data[j] >= 0x20 && data[j] <= 0x2F) j++; // intermediate bytes
                if (j >= data.size()) {
                    g_key_pending = data.substr(i); // incomplete: wait for more
                    return;
                }
                char fin = data[j];
                if (fin == '~' && params == "200") g_in_paste = true;
                else handle_csi(params, fin);
                i = j;
            } else if (data[i + 1] == 'O') { // SS3: application-mode arrows/Home/End
                if (i + 2 >= data.size()) {
                    g_key_pending = data.substr(i);
                    return;
                }
                handle_csi("", data[i + 2]);
                i += 2;
            }
            // other ESC <char> combinations: the ESC is dropped, the char handled normally
            continue;
        }
        if (c == 3) { // Ctrl+C: abort the current processing (CTRL+D exits)
            if (g_tool_prompt.active) {
                g_tool_prompt = ToolPrompt();
                add_line("Tool call cancelled.", 33);
            } else if (g_busy.load()) {
                // The chat worker notices g_abort, stops the turn and resets it.
                // The whole /run queue is killed with it.
                g_abort = true;
                size_t dropped = clear_queue();
                add_line(dropped > 0
                    ? "Aborting - queue cleared (" + std::to_string(dropped) + " prompts dropped)."
                    : "Aborting.", 33);
            } else if (queue_size() > 0) {
                size_t dropped = clear_queue();
                add_line("Queue cleared (" + std::to_string(dropped) + " prompts dropped).", 33);
            } else {
                add_line("Nothing to abort.", 33);
            }
            continue;
        }
        if (c == 1) { cur_home(); continue; }                        // Ctrl+A: cursor to start
        if (c == 5) { cur_end(); continue; }                         // Ctrl+E: cursor to end
        if (c == 11) { g_input.resize(g_input_pos); continue; }      // Ctrl+K: delete to end
        if (c == 21) { g_input.clear(); g_input_pos = 0; continue; } // Ctrl+U: clear line
        if (c == 23) { delete_word_left(); continue; }               // Ctrl+W: delete word
        if (c == 4) { // Ctrl+D
            if (g_input.empty() && !g_busy.load()) g_running = 0;
            continue;
        }
        if (c == 12) { // Ctrl+L: redraw
            g_clear_screen = true;
            continue;
        }
        if (c == 13 || c == 10) {
            submit();
            continue;
        }
        if (c == 127 || c == 8) { // Backspace: delete codepoint before cursor
            if (g_input_pos > 0) {
                cur_left();
                delete_at_cursor();
            }
            continue;
        }
        if (c >= 32) {
            g_input.insert(g_input_pos, 1, (char)c);
            g_input_pos++;
        }
    }
}

// ---------------------------------------------------------------- Events

static void apply_event(const Event& e) {
    if (e.kind == "delta") {
        // new content line: only if no content line is being streamed right now
        // (otherwise interleaved reasoning/content would end up on the same line)
        if (g_cur_line == std::string::npos || g_cur_line >= g_lines.size() ||
            g_cur_line != g_lines.size() - 1) {
            if (g_cur_reason_line != std::string::npos && g_cur_reason_line < g_lines.size() &&
                g_cur_reason_line == g_lines.size() - 1 && !g_lines[g_cur_reason_line].text.empty()) {
                g_lines.push_back({"", 37, false}); // blank line between reasoning and answer
                }
                g_lines.push_back({"", 37, false});
            g_cur_line = g_lines.size() - 1;
            }
            g_lines[g_cur_line].text += e.text;
        return;
    }
    if (e.kind == "reasoning") {
        // new reasoning block if the last reasoning line is no longer the last line
        // (e.g. content started in between)
        if (g_cur_reason_line == std::string::npos || g_cur_reason_line >= g_lines.size() ||
            g_cur_reason_line != g_lines.size() - 1) {
            g_lines.push_back({"… reasoning …", 90, false});
        g_lines.push_back({"", 90, false});
        g_cur_reason_line = g_lines.size() - 1;
            }
            g_lines[g_cur_reason_line].text += e.text;
            return;
    }
    if (e.kind == "line") {
        add_line(e.text, e.fg, e.bold);
        return;
    }
    if (e.kind == "tool") {
        add_line("Tool call: " + e.text, 33, true);
        return;
    }
    if (e.kind == "tool_prompt") {
        // An aux job found the tool and hands its parameter schema over; the
        // UI thread now asks for one value per parameter (see ToolPrompt).
        try {
            mj::Value v = mj::parse(e.text);
            ToolPrompt tp;
            tp.active = true;
            if (const mj::Value* s = v.find("server")) tp.server = s->as_string();
            if (const mj::Value* t = v.find("tool")) tp.tool = t->as_string();
            if (const mj::Value* ps = v.find("params")) {
                if (ps->is_array()) {
                    for (const auto& p : ps->arr) {
                        tp.names.push_back(p.find("name") ? p.find("name")->as_string() : std::string("?"));
                        tp.types.push_back(p.find("type") ? p.find("type")->as_string() : std::string("string"));
                        tp.descs.push_back(p.find("desc") ? p.find("desc")->as_string() : std::string());
                        tp.required.push_back(p.find("required") && p.find("required")->as_bool());
                    }
                }
            }
            g_tool_prompt = tp;
            add_line("Call tool " + g_tool_prompt.server + "." + g_tool_prompt.tool +
                     " - enter a value for each parameter (CTRL+C cancels):", 33, true);
            push_tool_prompt_line();
        } catch (...) {
            add_line("/tools: invalid tool_prompt payload", 31);
        }
        return;
    }
    if (e.kind == "toolres") {
        std::string t = e.text;
        if (t.size() > 600) t = utf8_truncate(t, 600) + " ... (truncated)";
        add_line("  <- " + t, 35);
        return;
    }
    if (e.kind == "error") {
        add_line("Error: " + e.text, 31);
        return;
    }
    if (e.kind == "status" || e.kind == "info") {
        add_line(e.text, 90);
        return;
    }
    if (e.kind == "perf") {
        g_perf = e.text; // live stats from the perf thread
        return;
    }
    if (e.kind == "done") {
        g_cur_line = std::string::npos;
        g_cur_reason_line = std::string::npos;
        return;
    }
}

// ---------------------------------------------------------------- main

static void print_usage() {
    printf(
        "----------------------------------\n"
        "llama-tui - llama.cpp cli chat app\n"
        "----------------------------------\n"
        "\n"
        "Invocation:\n"
        "\n"
        "  ./llama-tui [Options] [URL]\n"
        "\n"
        "Options:\n"
        "  URL                   llama.cpp server, default: http://127.0.0.1:8080\n"
        "  -h, --help            this help\n"
        "\n"
        "Environment:\n"
        "  LLAMA_TUI_URL=             llama.cpp server, default: http://127.0.0.1:8080\n"
        "                             Option overrides this!\n"
        "  LLAMA_TUI_API_KEY=         API-Key if needed\n"
        "  LLAMA_TUI_HTTP_TIMEOUT=    info fetch timeout in s (default 10)\n"
        "  LLAMA_TUI_TOOL_TIMEOUT=    tool execution timeout in s (default 120)\n"
        "  LLAMA_TUI_MAX_TOOL_ROUNDS= tool rounds per chat turn (default 300)\n"
        "  LLAMA_TUI_CONNECT_TIMEOUT= TCP connect timeout in s (default 30)\n"
        "  LLAMA_TUI_SSE_TIMEOUT=     chat stream deadline in s (default 1800)\n"
        "  LLAMA_TUI_SCROLLBACK=      max chat lines kept (default 50000, 0=unlimited)\n"
        "  LLAMA_TUI_CONTEXT_FILE=    load this file as project context instead of\n"
        "                             CLAUDE.md + AGENTS.md (/dev/null disables it)\n"
        "\n"
        "  All of these can be changed while running with /set NAME=value\n"
        "  (NAME without the LLAMA_TUI_ prefix), e.g. /set MAX_TOOL_ROUNDS=1000\n"
        "\n"
        "Inside App:\n"
        "\n");
    for (const auto& e : kHelpCommands) printf("%s\n", help_row(e).c_str());
    printf("\nKeys:\n\n");
    for (const auto& e : kHelpKeys) printf("%s\n", help_row(e).c_str());
}

// Waits (bounded) for a worker to finish, then joins it. A worker stuck in a call
// that cannot be interrupted (DNS) is detached instead. Returns false in that case.
static bool join_or_detach(std::thread& t, std::atomic<bool>& busy, int timeout_ms) {
    if (!t.joinable()) return true;
    for (int waited = 0; busy.load() && waited < timeout_ms; waited += 10) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (busy.load()) {
        t.detach();
        return false;
    }
    t.join();
    return true;
}

int main(int argc, char** argv) {
    // UTF-8 aware wcwidth() on glibc; musl does not need it but it is harmless
    std::setlocale(LC_CTYPE, "");

    // Configurable limits/timeouts (defaults in parentheses):
    //   LLAMA_TUI_HTTP_TIMEOUT=      info fetch timeout (10 s)
    //   LLAMA_TUI_TOOL_TIMEOUT=      tool execution timeout (120 s)
    //   LLAMA_TUI_MAX_TOOL_ROUNDS=   tool rounds per chat turn (300)
    //   LLAMA_TUI_CONNECT_TIMEOUT=   TCP connect timeout (30 s)
    //   LLAMA_TUI_SSE_TIMEOUT=       overall chat stream deadline (1800 s)
    //   LLAMA_TUI_SCROLLBACK=        max chat lines kept (50000; 0 = unlimited)
    g_http_timeout = env_long("LLAMA_TUI_HTTP_TIMEOUT", 10);
    g_tool_timeout = env_long("LLAMA_TUI_TOOL_TIMEOUT", 120);
    g_max_tool_rounds = (int)env_long("LLAMA_TUI_MAX_TOOL_ROUNDS", 300);
    http_set_connect_timeout(env_long("LLAMA_TUI_CONNECT_TIMEOUT", 30));
    http_set_sse_deadline(env_long("LLAMA_TUI_SSE_TIMEOUT", 1800));
    if (const char* sb = std::getenv("LLAMA_TUI_SCROLLBACK")) {
        char* end = nullptr;
        long n = std::strtol(sb, &end, 10);
        if (end != sb && *end == '\0' && n >= 0) g_scrollback = (size_t)n; // 0 = unlimited
    }
    if (const char* k = std::getenv("LLAMA_TUI_API_KEY")) g_api_key = k;

    bool have_url_arg = false;
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        }
    }
    if (const char* u = std::getenv("LLAMA_TUI_URL")) g_url = u;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-' && argv[i][1] != '\0') {
            fprintf(stderr, "Unknown option: %s (see --help)\n", argv[i]);
            return 2;
        }
        if (have_url_arg) {
            fprintf(stderr, "Unexpected argument: %s (see --help)\n", argv[i]);
            return 2;
        }
        g_url = argv[i];
        have_url_arg = true;
    }
    // remove trailing slash
    while (g_url.size() > 1 && g_url.back() == '/') g_url.pop_back();
    if (g_url.compare(0, 7, "http://") != 0) {
        fprintf(stderr, "Invalid URL: %s (only http:// is supported)\n", g_url.c_str());
        return 1;
    }
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "llama-tui needs an interactive terminal (stdin and stdout must be a tty).\n");
        return 1;
    }

    // sigaction instead of signal(): portable, without restart semantics
    for (int sig : {SIGINT, SIGTERM, SIGHUP, SIGWINCH}) {
        struct sigaction sa;
        std::memset(&sa, 0, sizeof(sa));
        sa.sa_handler = (sig == SIGWINCH) ? on_winch : on_signal;
        sigaction(sig, &sa, nullptr);
    }

    TermiosGuard tg;
    {
        // alternate screen, hide cursor, clear, enable bracketed paste
        const char* seq = "\x1b[?1049h\x1b[?25l\x1b[2J\x1b[?2004h";
        fwrite(seq, 1, std::strlen(seq), stdout);
        fflush(stdout);
    }

    // Wake-up pipe: worker threads write a byte on every event so poll()
    // returns immediately - streaming is not throttled by the poll timeout.
    if (pipe(g_wake_pipe) == 0) {
        for (int i = 0; i < 2; i++) {
            int fl = fcntl(g_wake_pipe[i], F_GETFL, 0);
            if (fl >= 0) fcntl(g_wake_pipe[i], F_SETFL, fl | O_NONBLOCK);
        }
    } else {
        g_wake_pipe[0] = g_wake_pipe[1] = -1; // fall back to polling only
    }

    // load project context (CLAUDE.md / AGENTS.md) before the first turn
    load_context_files();

    // connect in the background so the UI is usable (and shows progress) right away
    add_line("Connecting to " + g_url + " ...", 90);
    start_connect(true);
    start_perf_thread();

    render();
    while (g_running) {
        struct pollfd pfds[2];
        pfds[0].fd = STDIN_FILENO;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        int nfds = 1;
        if (g_wake_pipe[0] >= 0) {
            pfds[1].fd = g_wake_pipe[0];
            pfds[1].events = POLLIN;
            pfds[1].revents = 0;
            nfds = 2;
        }
        int pr = poll(pfds, (nfds_t)nfds, 30);

        bool dirty = false;
        if (pr > 0 && (pfds[0].revents & POLLIN)) {
            char buf[4096];
            ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n > 0) {
                handle_keys(std::string(buf, buf + n));
                dirty = true;
            } else if (n == 0) {
                g_running = 0;
            }
        } else if (pr > 0 && (pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL))) {
            g_running = 0; // terminal went away
        } else if (pr == 0 && !g_key_pending.empty()) {
            g_key_pending.clear(); // a lone ESC key press: nothing more is coming
        }
        if (pr > 0 && nfds == 2 && (pfds[1].revents & POLLIN)) {
            drain_wake_pipe(); // just clear the wake-up bytes
        }
        if (g_resized) {
            g_resized = 0;
            g_clear_screen = true;
            dirty = true;
        }
        Event e;
        while (pop_event(e)) {
            apply_event(e);
            dirty = true;
        }
        if (dirty) {
            // Frame pacing: render at most every kMinFrameMs. Tokens arrive
            // faster than a terminal can redraw; pacing keeps the output
            // smooth instead of flooding it with full redraws.
            long long since = now_ms() - g_last_render_ms;
            if (since < kMinFrameMs) {
                std::this_thread::sleep_for(std::chrono::milliseconds(kMinFrameMs - since));
            }
            render();
            g_last_render_ms = now_ms();
        }
    }

    // clean shutdown: all blocking network waits poll g_abort every ~200 ms
    g_abort = true;
    bool stuck = false;
    if (!join_or_detach(g_worker, g_busy, 3000)) stuck = true;
    if (!join_or_detach(g_aux, g_aux_busy, 3000)) stuck = true;
    if (!join_or_detach(g_perf_thread, g_perf_busy, 3000)) stuck = true;
    if (g_wake_pipe[0] >= 0) {
        close(g_wake_pipe[0]);
        close(g_wake_pipe[1]);
        g_wake_pipe[0] = g_wake_pipe[1] = -1;
    }
    {
        const char* seq = "\x1b[0m\x1b[?25h\x1b[?2004l\x1b[?1049l";
        fwrite(seq, 1, std::strlen(seq), stdout);
        fflush(stdout);
    }
    if (stuck) {
        // a detached thread may still touch globals: skip static destructors
        tg.restore();
        _exit(0);
    }
    return 0;
}
