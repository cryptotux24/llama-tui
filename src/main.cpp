// llama-tui: TUI chat client for llama.cpp (llama-server)
//
// - OpenAI-compatible chat completions (/v1/chat/completions, SSE streaming)
// - Tools are fetched from the server endpoint GET /tools and passed into the
//   chat request in OpenAI format (definition is already OAI-compatible).
// - Tool calls are executed via POST /tools (format see
//   tools/server/README-dev.md in the llama.cpp repo).
// - Performance data: timings from the completion + Prometheus /metrics
//   (if the server runs with --metrics) + /props.
//
// No external dependencies: sockets, termios, ANSI escape codes.
//
// Threading model:
//   UI thread    - owns all UI state (g_lines, g_input, ...), renders, reads keys.
//   chat worker  - one chat turn (streaming + tool rounds); talks to the UI only
//                  through the event queue.
//   aux worker   - /connect, /tools, /props, /metrics (so the UI never blocks).
// Shared state is protected by g_state_mtx (server info), g_msg_mtx (chat
// history) and g_q_mtx (event queue).

#include "json.hpp"
#include "http.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <clocale>
#include <csignal>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <mutex>
#include <poll.h>
#include <string>
#include <thread>
#include <vector>

#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>
#include <wchar.h>

// ---------------------------------------------------------------- globals

static std::string g_url = "http://127.0.0.1:8080"; // set once in main() before any thread starts

// Server info: written by the connect job, read by the UI and the chat worker.
static std::mutex g_state_mtx;
static std::string g_model;                // full model ID for API requests
static std::string g_model_short;          // short name for display
static std::vector<mj::Value> g_tools;     // OpenAI tool definitions
static std::atomic<bool> g_connected{false};
static std::atomic<bool> g_connecting{false};

// Chat history (OpenAI format). Only completed turns live here.
static std::mutex g_msg_mtx;
static std::vector<mj::Value> g_messages;

static std::atomic<bool> g_busy{false};     // a chat turn is running
static std::atomic<bool> g_aux_busy{false}; // a background command is running
static std::atomic<bool> g_abort{false};
static volatile sig_atomic_t g_running = 1; // set by the signal handler
static volatile sig_atomic_t g_resized = 0;
static std::thread g_worker;
static std::thread g_aux;

static const int kMaxToolRounds = 8;

struct Event {
    std::string kind; // delta|reasoning|line|tool|toolres|timing|done|error|info|status
    std::string text;
    mj::Value timing;
    int fg = 37;      // "line" only
    bool bold = false;
};
static std::mutex g_q_mtx;
static std::deque<Event> g_q;

static void push_event(Event e) {
    std::lock_guard<std::mutex> l(g_q_mtx);
    g_q.push_back(std::move(e));
}
static bool pop_event(Event& e) {
    std::lock_guard<std::mutex> l(g_q_mtx);
    if (g_q.empty()) return false;
    e = std::move(g_q.front());
    g_q.pop_front();
    return true;
}
static void push_line(const std::string& text, int fg = 37, bool bold = false) {
    push_event(Event{"line", text, mj::Value(), fg, bold});
}

static HttpHeaderList auth_headers() {
    HttpHeaderList h;
    const char* k = std::getenv("LLAMA_TUI_API_KEY");
    if (k && *k) h.push_back({"Authorization", std::string("Bearer ") + k});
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
// print: no terminal control sequences, no layout-breaking control characters.
// Keeps '\n'; tabs become spaces; invalid UTF-8 becomes U+FFFD.
static std::string sanitize(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        uint32_t cp; size_t len;
        bool ok = utf8_next(s, i, cp, len);
        if (!ok) {
            out += "\xEF\xBF\xBD";
        } else if (cp == '\n') {
            out += '\n';
        } else if (cp == '\t') {
            out += "    ";
        } else if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp < 0xA0) ||
            (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069)) {
            // ESC, CR, other C0/C1 controls and bidi overrides are dropped
            } else {
                out.append(s, i, len);
            }
            i += len;
    }
    return out;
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

static void add_line(const std::string& text, int fg = 37, bool bold = false) {
    g_lines.push_back({text, fg, bold});
    g_cur_line = std::string::npos;
    g_cur_reason_line = std::string::npos;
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
    std::string state = g_connecting.load() ? "connecting"
    : (g_busy.load() || g_aux_busy.load()) ? "busy"
    : (g_connected.load() ? "ready" : "OFFLINE");
    std::string top = " llama-tui · " + (model.empty() ? std::string("-") : model) +
    " · " + std::to_string(ntools) + " tools · " + state;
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

    // performance bar
    rows.push_back({g_perf, 37, false, true, false});

    // input line: "> " + a window of the input around the cursor
    const size_t avail = (size_t)(w - 3); // text cells; leaves room for the cursor at the end
    std::string disp = input_display(g_input);
    size_t cursor_cells = cell_count(input_display(g_input.substr(0, g_input_pos)));
    size_t start = cursor_cells >= avail ? cursor_cells - avail + 1 : 0;
    rows.push_back({"> " + slice_cells(disp, start, avail), 32, false, false, false});

    std::string out = g_clear_screen ? "\x1b[2J\x1b[H" : "\x1b[H";
    g_clear_screen = false;
    for (size_t i = 0; i < rows.size() && (int)i < h; i++) {
        out += "\x1b[2K" + style_row(rows[i], (size_t)w);
        if (i + 1 < rows.size()) out += "\r\n";
    }
    out += "\x1b[K";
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
    HttpResult r = http_request(g_url + "/props", "GET", "", auth_headers(), 10, is_aborted);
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
    if (const mj::Value* v = p.find("total_slots")) si.total_slots = (int)v->as_number();
    if (const mj::Value* dgs = p.find("default_generation_settings")) {
        if (const mj::Value* nc = dgs->find("n_ctx")) si.n_ctx = (int)nc->as_number();
    }

    // model ID via /v1/models
    HttpResult m = http_request(g_url + "/v1/models", "GET", "", auth_headers(), 10, is_aborted);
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
    HttpResult t = http_request(g_url + "/tools", "GET", "", auth_headers(), 10, is_aborted);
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
        } else {
            g_model.clear();
            g_model_short.clear();
            g_tools.clear();
        }
        g_connected = ok;
    }
    g_connecting = false;
    if (ok) {
        // model and tool count are already in the top bar -> only add the rest here
        push_line("Connected: " + g_url +
        (!si.build_info.empty() ? (" · build " + si.build_info) : "") +
        " · " + std::to_string(si.total_slots) + " slots" +
        " · n_ctx " + std::to_string(si.n_ctx), 32);
        if (startup) push_line("/help for commands · ENTER send · CTRL+C exit", 90);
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

static void job_tools() {
    HttpResult r = http_request(g_url + "/tools", "GET", "", auth_headers(), 10, is_aborted);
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
        push_line("Available server tools (" + std::to_string(v.arr.size()) + "):", 33, true);
        for (const auto& e : v.arr) {
            std::string name = e.find("tool") ? e.find("tool")->as_string() : "?";
            std::string type = e.find("type") ? e.find("type")->as_string() : "?";
            std::string desc;
            if (const mj::Value* def = e.find("definition")) {
                if (const mj::Value* fn = def->find("function")) {
                    if (const mj::Value* d = fn->find("description")) desc = d->as_string();
                }
            }
            size_t sp = desc.find('\n');
            if (sp != std::string::npos) desc = desc.substr(0, sp);
            push_line("  " + name + " [" + type + "]" + (desc.empty() ? "" : " - " + desc), 36);
        }
    } catch (...) {
        push_line("/tools: invalid JSON", 31);
    }
}

static void job_props() {
    HttpResult r = http_request(g_url + "/props", "GET", "", auth_headers(), 10, is_aborted);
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
            push_line("  Slots: " + std::to_string((int)v->as_number()), 36);
        if (const mj::Value* dgs = p.find("default_generation_settings")) {
            if (const mj::Value* nc = dgs->find("n_ctx"))
                push_line("  n_ctx: " + std::to_string((int)nc->as_number()), 36);
        }
        if (const mj::Value* v = p.find("is_sleeping"))
            push_line(std::string("  sleeping: ") + (v->as_bool() ? "yes" : "no"), 36);
    } catch (...) {
        push_line("/props: invalid JSON", 31);
    }
}

static void job_metrics() {
    HttpResult r = http_request(g_url + "/metrics", "GET", "", auth_headers(), 10, is_aborted);
    if (!r.ok()) {
        push_line("/metrics not available (start server with --metrics?). HTTP " +
        std::to_string(r.status), 33);
        return;
    }
    // parse Prometheus text: "name{labels} value" or "name value"
    std::vector<std::pair<std::string, double>> metrics;
    size_t start = 0;
    while (start < r.body.size()) {
        size_t e = r.body.find('\n', start);
        if (e == std::string::npos) e = r.body.size();
        std::string line = r.body.substr(start, e - start);
        start = e + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        size_t sp = line.find_last_of(' ');
        if (sp == std::string::npos) continue;
        std::string name = line.substr(0, sp);
        size_t brace = name.find('{');
        if (brace != std::string::npos) name = name.substr(0, brace);
        double val = strtod(line.substr(sp + 1).c_str(), nullptr);
        metrics.emplace_back(name, val);
    }
    push_line("Engine metrics (/metrics):", 33, true);
    static const char* wanted[] = {
        "llamacpp:prompt_tokens_total",
        "llamacpp:prompt_seconds_total",
        "llamacpp:prompt_tokens_seconds",
        "llamacpp:tokens_predicted_total",
        "llamacpp:tokens_predicted_seconds_total",
        "llamacpp:predicted_tokens_seconds",
        "llamacpp:requests_processing",
        "llamacpp:requests_deferred",
        "llamacpp:n_tokens_max",
    };
    for (const char* w : wanted) {
        for (const auto& m : metrics) {
            if (m.first == w) {
                char buf[64];
                snprintf(buf, sizeof(buf), "%.2f", m.second);
                push_line(std::string("  ") + w + " = " + buf, 36);
                break;
            }
        }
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

static void chat_worker_run() {
    std::vector<mj::Value> msgs;
    {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        msgs = g_messages; // includes the user message that started this turn
    }
    const size_t base = msgs.size();
    bool completed = false;
    std::string fail_reason;

    for (int round = 1; ; round++) {
        if (g_abort.load()) { fail_reason = "aborted"; break; }
        if (round > kMaxToolRounds) {
            push_event({"info", "Tool round limit (" + std::to_string(kMaxToolRounds) +
                ") reached - stopping.", mj::Value()});
            // keep the history well-formed: it has to end with an assistant message
            msgs.push_back(make_assistant("(Stopped: tool round limit reached.)"));
            completed = true;
            break;
        }

        // snapshot of the server info for this round
        std::string model;
        std::vector<mj::Value> tools;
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

        bool ok = http_sse(g_url + "/v1/chat/completions", mj::dump(req), auth_headers(),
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
                               const mj::Value* ch = v.find("choices");
                               if (!ch || !ch->is_array() || ch->arr.empty()) return;
                               const mj::Value& c = ch->arr[0];
                               const mj::Value* d = c.find("delta");
                               if (!d) return;
                               if (const mj::Value* dc = d->find("content")) {
                                   if (dc->is_string() && !dc->str.empty()) {
                                       content += dc->str;
                                       push_event({"delta", dc->str, mj::Value()});
                                   }
                               }
                               if (const mj::Value* rc = d->find("reasoning_content")) {
                                   if (rc->is_string() && !rc->str.empty()) {
                                       reasoning += rc->str;
                                       push_event({"reasoning", rc->str, mj::Value()});
                                   }
                               }
                               if (const mj::Value* tcs = d->find("tool_calls")) {
                                   if (!tcs->is_array()) return;
                                   for (const auto& tc : tcs->arr) {
                                       int idx = 0;
                                       if (const mj::Value* ix = tc.find("index")) {
                                           idx = (int)ix->as_number();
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
                push_event({"error", "Generation aborted.", mj::Value()});
            } else {
                push_event({"error", "Request failed: " + fail_reason, mj::Value()});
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

        if (!timings.is_null()) push_event({"timing", "", timings});

        if (calls.empty()) {
            completed = true;
            break;
        }

        // execute tools via POST /tools (no confirmation - by design)
        for (const auto& tc : calls) {
            push_event({"tool", tc.name + (tc.args == "{}" ? "" : " " + tc.args), mj::Value()});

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
                mj::Value body = mj::mkObj();
                body["tool"] = mj::mkStr(tc.name);
                body["params"] = params;
                HttpResult r = http_request(g_url + "/tools", "POST", mj::dump(body),
                                            auth_headers(), 120, is_aborted);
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
            if (result.size() > 4000) {
                result = utf8_truncate(result, 4000) + " ... (truncated)";
            }
            push_event({"toolres", result, mj::Value()});

            mj::Value tm = mj::mkObj();
            tm["role"] = mj::mkStr("tool");
            tm["tool_call_id"] = mj::mkStr(tc.id);
            tm["content"] = mj::mkStr(result);
            msgs.push_back(tm);
        }
    }

    // Commit the turn to the history.
    {
        std::lock_guard<std::mutex> l(g_msg_mtx);
        if (completed || msgs.size() > base) {
            if (!completed) {
                // some rounds (with tool results) happened before the failure: keep them
                // and close the turn so the history stays well-formed
                msgs.push_back(make_assistant("[Generation interrupted: " + fail_reason + "]"));
            }
            g_messages.insert(g_messages.end(), msgs.begin() + (long)base, msgs.end());
        } else if (g_messages.size() == base && base > 0) {
            g_messages.pop_back(); // nothing was produced: drop the dangling user message
            if (!g_abort.load()) {
                push_event({"info", "Message not kept in history (press ↑ to edit and resend).",
                    mj::Value()});
            }
        }
    }
}

static void chat_worker() {
    try {
        chat_worker_run();
    } catch (const std::exception& ex) {
        push_event({"error", std::string("Internal error: ") + ex.what(), mj::Value()});
    } catch (...) {
        push_event({"error", "Internal error", mj::Value()});
    }
    push_event({"done", "", mj::Value()});
    g_busy = false;
}

// ---------------------------------------------------------------- help

struct HelpEntry {
    const char* key;
    const char* desc;
};

static const HelpEntry kHelpCommands[] = {
    {"/help",     "show help"},
    {"/tools",    "show tools"},
    {"/props",    "show props"},
    {"/metrics",  "show metrics"},
    {"/connect",  "reconnect to llama.cpp server"},
    {"/clear",    "delete chat history"},
    {"/quit",     "exit the app"},
    {"//text",    "send a message that starts with a slash (\"/text\")"},
};

static const HelpEntry kHelpKeys[] = {
    {"ENTER",               "send message"},
    {"CTRL+C",              "exit the app"},
    {"CTRL+D",              "exit the app (when the input line is empty)"},
    {"←/→",                 "move cursor in the input line"},
    {"↑/↓",                 "previous/next input (history)"},
    {"HOME/END, CTRL+A/E",  "cursor to start/end of input"},
    {"CTRL+K/U/W",          "delete to end / clear line / delete word"},
    {"DEL",                 "delete codepoint at cursor"},
    {"PGUP/PGDN",           "scroll the chat"},
    {"CTRL+L",              "redraw the screen"},
    {"(paste)",             "multi-line paste stays one message (newline shown as ¶)"},
};

static std::string help_row(const HelpEntry& e) {
    return "  " + pad_width(e.key, 22) + e.desc;
}

// ---------------------------------------------------------------- commands

static void run_aux_command(void (*job)()) {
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
        if (g_busy.load()) {
            add_line("Busy - please wait for the current response.", 33);
            return;
        }
        g_lines.clear();
        g_cur_line = std::string::npos;
        g_cur_reason_line = std::string::npos;
        g_scroll = 0;
        g_last_total = 0;
        std::lock_guard<std::mutex> l(g_msg_mtx);
        g_messages.clear();
        return;
    }
    if (cmd == "/tools") { run_aux_command(job_tools); return; }
    if (cmd == "/props") { run_aux_command(job_props); return; }
    if (cmd == "/metrics") { run_aux_command(job_metrics); return; }
    if (cmd == "/connect") { start_connect(false); return; }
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
    if (text.empty()) {
        g_input.clear();
        g_input_pos = 0;
        return;
    }

    // "/command" runs a command; "//text" sends "/text" as a normal message
    bool is_command = text[0] == '/' && !(text.size() >= 2 && text[1] == '/');
    if (is_command) {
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
        g_worker = std::thread(chat_worker);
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

    for (size_t i = 0; i < data.size(); i++) {
        unsigned char c = (unsigned char)data[i];

        if (g_in_paste) {
            if (c == 3) { // Ctrl+C always works
                g_abort = true;
                g_running = 0;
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
        if (c == 3) { // Ctrl+C: exit the app
            g_abort = true;
            g_running = 0;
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
    if (e.kind == "timing") {
        const mj::Value& t = e.timing;
        auto f = [&](const char* key, int prec) {
            char buf[32];
            const mj::Value* v = t.find(key);
            if (!v || !v->is_number()) return std::string("-");
            snprintf(buf, sizeof(buf), "%.*f", prec, v->as_number());
            return std::string(buf);
        };
        auto i = [&](const char* key) -> std::string {
            const mj::Value* v = t.find(key);
            if (!v || !v->is_number()) return std::string("-");
            return std::to_string((long long)v->as_number());
        };
        g_perf = "PP " + f("prompt_per_second", 1) + " t/s (" + i("prompt_n") + "+" + i("cache_n") +
        " tok) | TG " + f("predicted_per_second", 1) + " t/s (" + i("predicted_n") +
        " tok, " + f("predicted_per_token_ms", 1) + " ms/tok)";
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
        "  LLAMA_TUI_URL=        llama.cpp server, default: http://127.0.0.1:8080\n"
        "                        Option overrides this!\n"
        "  LLAMA_TUI_API_KEY=    API-Key if needed\n"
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

    // connect in the background so the UI is usable (and shows progress) right away
    add_line("Connecting to " + g_url + " ...", 90);
    start_connect(true);

    render();
    while (g_running) {
        struct pollfd pfd;
        pfd.fd = STDIN_FILENO;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, 30);

        bool dirty = false;
        if (pr > 0 && (pfd.revents & POLLIN)) {
            char buf[4096];
            ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
            if (n > 0) {
                handle_keys(std::string(buf, buf + n));
                dirty = true;
            } else if (n == 0) {
                g_running = 0;
            }
        } else if (pr > 0 && (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))) {
            g_running = 0; // terminal went away
        } else if (pr == 0 && !g_key_pending.empty()) {
            g_key_pending.clear(); // a lone ESC key press: nothing more is coming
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
        if (dirty) render();
    }

    // clean shutdown: all blocking network waits poll g_abort every ~200 ms
    g_abort = true;
    bool stuck = false;
    if (!join_or_detach(g_worker, g_busy, 3000)) stuck = true;
    if (!join_or_detach(g_aux, g_aux_busy, 3000)) stuck = true;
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
