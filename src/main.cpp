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

#include "json.hpp"
#include "http.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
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

static std::string g_url = "http://127.0.0.1:8080";
static std::string g_model;       // full model ID for API requests
static std::string g_model_short; // short name for display
static std::string g_model_path;
static std::string g_build_info;
static int g_n_ctx = 0;
static int g_total_slots = 0;
static bool g_connected = false;

static std::vector<mj::Value> g_tools;     // OpenAI-Tool-Definitionen
static std::vector<std::string> g_tool_names;
static std::vector<mj::Value> g_messages;  // chat history (OpenAI format)

static std::atomic<bool> g_busy{false};
static std::atomic<bool> g_abort{false};
static volatile sig_atomic_t g_running = 1; // wird vom Signal-Handler gesetzt
static volatile sig_atomic_t g_resized = 0;
static std::thread g_worker;

struct Event {
    std::string kind; // delta|status|tool|toolres|timing|done|error|info
    std::string text;
    mj::Value timing;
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
    e = g_q.front();
    g_q.pop_front();
    return true;
}

static HttpHeaderList auth_headers() {
    HttpHeaderList h;
    const char* k = std::getenv("LLAMA_TUI_API_KEY");
    if (k && *k) h.push_back({"Authorization", std::string("Bearer ") + k});
    return h;
}

// ---------------------------------------------------------------- UI-State

struct Line {
    std::string text;
    int fg = 37;
    bool bold = false;
};

static std::vector<Line> g_lines;
static size_t g_cur_line = std::string::npos;       // current streaming assistant line
static size_t g_cur_reason_line = std::string::npos; // current reasoning line
static std::string g_input;
static size_t g_input_pos = 0; // Cursorposition in g_input (Byte-Offset, immer an einer Codepoint-Grenze)
static std::vector<std::string> g_history;
static int g_hist_idx = -1; // -1 = new input
static std::string g_hist_tmp;
static std::string g_perf = "Performance: -";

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
            t.c_oflag &= ~OPOST; // wir schreiben \r\n explizit; kein ONLCR-Double-CR
            t.c_cc[VMIN] = 0;
            t.c_cc[VTIME] = 0;
            tcsetattr(STDIN_FILENO, TCSANOW, &t);
        }
    }
    ~TermiosGuard() {
        if (ok) tcsetattr(STDIN_FILENO, TCSANOW, &orig);
    }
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

// UTF-8 decoding: returns codepoint and byte length
static bool utf8_next(const std::string& s, size_t i, uint32_t& cp, size_t& len) {
    unsigned char c = (unsigned char)s[i];
    if (c < 0x80) { cp = c; len = 1; return true; }
    if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
        cp = ((uint32_t)(c & 0x1F) << 6) | ((unsigned char)s[i + 1] & 0x3F);
        len = 2; return true;
    }
    if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {
        cp = ((uint32_t)(c & 0x0F) << 12) | (((unsigned char)s[i + 1] & 0x3F) << 6) |
             ((unsigned char)s[i + 2] & 0x3F);
        len = 3; return true;
    }
    if ((c & 0xF8) == 0xF0 && i + 3 < s.size()) {
        cp = ((uint32_t)(c & 0x07) << 18) | (((unsigned char)s[i + 1] & 0x3F) << 12) |
             (((unsigned char)s[i + 2] & 0x3F) << 6) | ((unsigned char)s[i + 3] & 0x3F);
        len = 4; return true;
    }
    cp = c; len = 1; return false; // invalid sequence: take 1 byte
}

// Display width in terminal cells (emoji/CJK = 2, combining marks = 0).
// Important: the terminal counts cells, not codepoints - otherwise a line
// with emoji exceeds the width, wraps and corrupts the screen layout.
static int char_cells(uint32_t cp) {
    int w = wcwidth((wchar_t)cp);
    return w < 0 ? 0 : w;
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

static std::vector<std::string> wrap_text(const std::string& text, size_t width) {
    std::vector<std::string> out;
    if (width == 0) width = 1;
    size_t start = 0;
    while (true) {
        size_t nl = text.find('\n', start);
        std::string seg = (nl == std::string::npos) ? text.substr(start)
                                                    : text.substr(start, nl - start);
        if (cell_count(seg) <= width) {
            out.push_back(seg);
        } else {
            std::string cur;
            size_t cells = 0;
            for (size_t i = 0; i < seg.size();) {
                uint32_t cp; size_t len;
                utf8_next(seg, i, cp, len);
                size_t w = (size_t)char_cells(cp);
                if (cells + w > width && !cur.empty()) {
                    out.push_back(cur);
                    cur.clear();
                    cells = 0;
                }
                cur.append(seg, i, len);
                cells += w;
                i += len;
            }
            if (!cur.empty()) out.push_back(cur);
        }
        if (nl == std::string::npos) break;
        start = nl + 1;
    }
    return out;
}

struct Row {
    std::string text;
    int fg = 37;
    bool bold = false;
    bool dim = false;
    bool rev = false;
};

static std::string style_row(const Row& r, size_t w) {
    std::string t = pad_width(trunc_width(r.text, w), w);
    std::string out;
    if (r.rev) out += "\x1b[7m";
    else if (r.dim) out += "\x1b[2m";
    else out += "\x1b[" + std::to_string(r.fg) + "m";
    if (r.bold) out += "\x1b[1m";
    out += t;
    out += "\x1b[0m";
    return out;
}

static void render() {
    int w, h;
    get_size(w, h);
    if (h < 6) h = 6;

    std::vector<Row> rows;
    rows.reserve(h);

    // top status bar (compact: short model name, no duplicates)
    std::string state = g_busy.load() ? "busy" : (g_connected ? "ready" : "OFFLINE");
    std::string top = " llama-tui · " + (g_model_short.empty() ? "-" : g_model_short) +
                      " · " + std::to_string(g_tools.size()) + " tools · " + state;
    rows.push_back({top, 37, false, false, true});

    // chat area
    std::vector<Row> vis;
    for (const auto& ln : g_lines) {
        for (const auto& t : wrap_text(ln.text, (size_t)w)) {
            vis.push_back({t, ln.fg, ln.bold});
        }
    }
    // Chat area is exactly chat_h rows. When the content overflows, one of
    // those rows is the marker line, so only chat_h - 1 content rows fit.
    // (An off-by-one here would push the input line past row h, and it would
    // never be rendered.)
    int chat_h = h - 3;
    if (vis.size() > (size_t)chat_h) {
        rows.push_back(Row{"  ... (older messages above)", 90, false, true, false});
        size_t first = vis.size() - (size_t)(chat_h - 1);
        for (size_t i = first; i < vis.size(); i++) {
            rows.push_back(vis[i]);
        }
    } else {
        for (const auto& r : vis) {
            rows.push_back(r);
        }
    }
    // pad so that incl. perf and input line there are exactly h rows
    while ((int)rows.size() < h - 2) {
        rows.push_back(Row{"", 37, false, false, false});
    }

    // Performance-Leiste
    rows.push_back({g_perf, 37, false, true, false});

    // input line
    rows.push_back({"> " + g_input, 32, false, false, false});

    std::string out = "\x1b[H";
    for (size_t i = 0; i < rows.size() && (int)i < h; i++) {
        out += "\x1b[2K" + style_row(rows[i], (size_t)w);
        if (i + 1 < rows.size()) out += "\r\n";
    }
    out += "\x1b[K";
    // "> " is 2 chars; cursor sits after prompt + input prefix (in cells)
    int col = (int)(3 + cell_count(g_input.substr(0, g_input_pos)));
    if (col > w) col = w;
    out += "\x1b[" + std::to_string(h) + ";" + std::to_string(col) + "H\x1b[?25h";
    fwrite(out.data(), 1, out.size(), stdout);
    fflush(stdout);
}

// ---------------------------------------------------------------- connection

static bool do_connect(std::string& err) {
    g_connected = false;
    g_tools.clear();
    g_tool_names.clear();
    g_model.clear();
    g_model_path.clear();
    g_build_info.clear();
    g_n_ctx = 0;
    g_total_slots = 0;

    HttpResult r = http_request(g_url + "/props", "GET", "", auth_headers(), 10);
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
    if (const mj::Value* v = p.find("model_path")) g_model_path = v->as_string();
    if (const mj::Value* v = p.find("build_info")) g_build_info = v->as_string();
    if (const mj::Value* v = p.find("total_slots")) g_total_slots = (int)v->as_number();
    if (const mj::Value* dgs = p.find("default_generation_settings")) {
        if (const mj::Value* nc = dgs->find("n_ctx")) g_n_ctx = (int)nc->as_number();
    }

    // model ID via /v1/models
    HttpResult m = http_request(g_url + "/v1/models", "GET", "", auth_headers(), 10);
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
                        if (id->is_string() && !id->str.empty()) { g_model = id->str; break; }
                    }
                }
            }
        } catch (...) {}
    }
    if (g_model.empty() && !g_model_path.empty()) {
        size_t slash = g_model_path.find_last_of('/');
        g_model = (slash == std::string::npos) ? g_model_path : g_model_path.substr(slash + 1);
    }
    if (g_model.empty()) g_model = "default";
    {
        size_t slash = g_model.find_last_of('/');
        g_model_short = (slash == std::string::npos) ? g_model : g_model.substr(slash + 1);
        // drop the ".gguf" suffix for display
        const std::string suffix = ".gguf";
        if (g_model_short.size() > suffix.size() &&
            g_model_short.compare(g_model_short.size() - suffix.size(), suffix.size(), suffix) == 0) {
            g_model_short.erase(g_model_short.size() - suffix.size());
        }
    }

    // fetch tools from the server (GET /tools) and adopt them as OpenAI definitions
    HttpResult t = http_request(g_url + "/tools", "GET", "", auth_headers(), 10);
    if (t.ok()) {
        try {
            mj::Value tv = mj::parse(t.body);
            if (tv.is_array()) {
                for (const auto& e : tv.arr) {
                    const mj::Value* def = e.find("definition");
                    if (def && def->is_object()) {
                        g_tools.push_back(*def);
                        if (const mj::Value* fn = def->find("function")) {
                            if (const mj::Value* nm = fn->find("name")) {
                                g_tool_names.push_back(nm->as_string());
                            }
                        }
                    }
                }
            }
        } catch (...) {}
    }

    g_connected = true;
    return true;
}

// ---------------------------------------------------------------- chat worker

static void chat_worker() {
    std::vector<mj::Value> msgs = g_messages; // copy of the history
    int round = 0;

    while (round++ < 8 && !g_abort.load()) {
        mj::Value req = mj::mkObj();
        req["model"] = mj::mkStr(g_model);
        mj::Value marr = mj::mkArr();
        for (const auto& m : msgs) marr.push(m);
        req["messages"] = marr;
        req["stream"] = mj::mkBool(true);
        if (!g_tools.empty()) {
            mj::Value tarr = mj::mkArr();
            for (const auto& t : g_tools) tarr.push(t);
            req["tools"] = tarr;
        }

        std::string content;
        std::vector<mj::Value> tool_calls; // {id, name, args(string)}
        mj::Value timings;
        std::string err;
        long status = 0;

        bool ok = http_sse(g_url + "/v1/chat/completions", mj::dump(req), auth_headers(),
                           [] { return g_abort.load(); },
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
                               if (const mj::Value* d = c.find("delta")) {
                                   if (const mj::Value* dc = d->find("content")) {
                                       if (dc->is_string() && !dc->str.empty()) {
                                           content += dc->str;
                                           push_event({"delta", dc->str, mj::Value()});
                                       }
                                   }
                                   if (const mj::Value* rc = d->find("reasoning_content")) {
                                       if (rc->is_string() && !rc->str.empty()) {
                                           push_event({"reasoning", rc->str, mj::Value()});
                                       }
                                   }
                                   if (const mj::Value* tcs = d->find("tool_calls")) {
                                       if (tcs->is_array()) {
                                           for (const auto& tc : tcs->arr) {
                                               int idx = 0;
                                               if (const mj::Value* ix = tc.find("index")) {
                                                   idx = (int)ix->as_number();
                                               }
                                               if (idx < 0) idx = (int)tool_calls.size();
                                               while ((int)tool_calls.size() <= idx) {
                                                   tool_calls.push_back(mj::mkObj());
                                               }
                                               mj::Value& slot = tool_calls[(size_t)idx];
                                               if (const mj::Value* id = tc.find("id")) {
                                                   if (id->is_string()) slot["id"] = *id;
                                               }
                                               if (const mj::Value* fn = tc.find("function")) {
                                                   if (const mj::Value* nm = fn->find("name")) {
                                                       if (nm->is_string()) slot["name"] = *nm;
                                                   }
                                                   if (const mj::Value* ar = fn->find("arguments")) {
                                                       if (ar->is_string()) {
                                                           mj::Value& a = slot["args"];
                                                           if (a.is_null()) a = mj::mkStr("");
                                                           a.str += ar->str;
                                                       }
                                                   }
                                               }
                                           }
                                       }
                                   }
                               }
                           },
                           err, status);

        if (!ok) {
            if (g_abort.load()) {
                push_event({"error", "Generation aborted.", mj::Value()});
            } else {
                push_event({"error",
                            "Request failed: " +
                                (err.empty() ? ("HTTP " + std::to_string(status)) : err),
                            mj::Value()});
            }
            break;
        }
        if (g_abort.load()) break;

        // assistant message into history
        mj::Value am = mj::mkObj();
        am["role"] = mj::mkStr("assistant");
        am["content"] = mj::mkStr(content);
        if (!tool_calls.empty()) {
            mj::Value tca = mj::mkArr();
            for (size_t k = 0; k < tool_calls.size(); k++) {
                const mj::Value& tc = tool_calls[k];
                std::string id = tc.find("id") ? tc.find("id")->as_string() : "";
                if (id.empty()) id = "call_" + std::to_string(round) + "_" + std::to_string(k);
                std::string name = tc.find("name") ? tc.find("name")->as_string() : "";
                std::string args = tc.find("args") ? tc.find("args")->as_string() : "";
                if (args.empty()) args = "{}";
                mj::Value e = mj::mkObj();
                e["id"] = mj::mkStr(id);
                e["type"] = mj::mkStr("function");
                mj::Value fn = mj::mkObj();
                fn["name"] = mj::mkStr(name);
                fn["arguments"] = mj::mkStr(args);
                e["function"] = fn;
                tca.push(e);
            }
            am["tool_calls"] = tca;
        }
        msgs.push_back(am);

        if (tool_calls.empty()) {
            if (!timings.is_null()) push_event({"timing", "", timings});
            break;
        }

        // execute tools via POST /tools
        for (size_t k = 0; k < tool_calls.size(); k++) {
            const mj::Value& tc = tool_calls[k];
            std::string id = tc.find("id") ? tc.find("id")->as_string() : "";
            if (id.empty()) id = "call_" + std::to_string(round) + "_" + std::to_string(k);
            std::string name = tc.find("name") ? tc.find("name")->as_string() : "";
            std::string args = tc.find("args") ? tc.find("args")->as_string() : "{}";
            if (args.empty()) args = "{}";

            push_event({"tool", name + (args == "{}" ? "" : " " + args), mj::Value()});

            mj::Value body = mj::mkObj();
            body["tool"] = mj::mkStr(name);
            mj::Value params;
            try {
                params = mj::parse(args);
            } catch (...) {
                params = mj::mkObj();
            }
            if (!params.is_object()) params = mj::mkObj();
            body["params"] = params;

            HttpResult r = http_request(g_url + "/tools", "POST", mj::dump(body),
                                        auth_headers(), 120);
            std::string result;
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
            if (result.size() > 4000) {
                result = result.substr(0, 4000) + " ... (truncated)";
            }
            push_event({"toolres", result, mj::Value()});

            mj::Value tm = mj::mkObj();
            tm["role"] = mj::mkStr("tool");
            tm["tool_call_id"] = mj::mkStr(id);
            tm["content"] = mj::mkStr(result);
            msgs.push_back(tm);
        }
    }

    push_event({"done", "", mj::Value()});
    g_busy = false;
}

// ---------------------------------------------------------------- Kommandos

static void cmd_tools() {
    if (!g_connected) {
        add_line("Not connected. Run /connect.", 31);
        return;
    }
    HttpResult r = http_request(g_url + "/tools", "GET", "", auth_headers(), 10);
    if (!r.ok()) {
        add_line("/tools failed: " + (r.error.empty() ? std::to_string(r.status) : r.error), 31);
        return;
    }
    try {
        mj::Value v = mj::parse(r.body);
        if (!v.is_array() || v.arr.empty()) {
            add_line("No tools from server (start llama-server with --tools).", 33);
            return;
        }
        add_line("Available server tools (" + std::to_string(v.arr.size()) + "):", 33, true);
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
            add_line("  " + name + " [" + type + "]" + (desc.empty() ? "" : " - " + desc), 36);
        }
    } catch (...) {
        add_line("/tools: invalid JSON", 31);
    }
}

static void cmd_props() {
    if (!g_connected) {
        add_line("Not connected. Run /connect.", 31);
        return;
    }
    HttpResult r = http_request(g_url + "/props", "GET", "", auth_headers(), 10);
    if (!r.ok()) {
        add_line("/props failed: " + (r.error.empty() ? std::to_string(r.status) : r.error), 31);
        return;
    }
    try {
        mj::Value p = mj::parse(r.body);
        add_line("Server properties (/props):", 33, true);
        if (const mj::Value* v = p.find("model_path")) add_line("  Model: " + v->as_string(), 36);
        if (const mj::Value* v = p.find("build_info")) add_line("  Build: " + v->as_string(), 36);
        if (const mj::Value* v = p.find("total_slots"))
            add_line("  Slots: " + std::to_string((int)v->as_number()), 36);
        if (const mj::Value* dgs = p.find("default_generation_settings")) {
            if (const mj::Value* nc = dgs->find("n_ctx"))
                add_line("  n_ctx: " + std::to_string((int)nc->as_number()), 36);
        }
        if (const mj::Value* v = p.find("is_sleeping"))
            add_line(std::string("  sleeping: ") + (v->as_bool() ? "yes" : "no"), 36);
    } catch (...) {
        add_line("/props: invalid JSON", 31);
    }
}

static void cmd_metrics() {
    if (!g_connected) {
        add_line("Not connected. Run /connect.", 31);
        return;
    }
    HttpResult r = http_request(g_url + "/metrics", "GET", "", auth_headers(), 10);
    if (!r.ok()) {
        add_line("/metrics not available (start server with --metrics?). HTTP " +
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
        if (line.empty() || line[0] == '#') continue;
        size_t sp = line.find_last_of(' ');
        if (sp == std::string::npos) continue;
        std::string name = line.substr(0, sp);
        size_t brace = name.find('{');
        if (brace != std::string::npos) name = name.substr(0, brace);
        double val = strtod(line.substr(sp + 1).c_str(), nullptr);
        metrics.emplace_back(name, val);
    }
    add_line("Engine metrics (/metrics):", 33, true);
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
                add_line(std::string("  ") + w + " = " + buf, 36);
                break;
            }
        }
    }
}

static void run_command(const std::string& cmd) {
    if (cmd == "/help" || cmd == "/h") {
        add_line("Inside App:", 33, true);
        add_line("  /help                 show help", 36);
        add_line("  /tools                show tools", 36);
        add_line("  /props                show props", 36);
        add_line("  /metrics              show metrics", 36);
        add_line("  /connect              reconnect to llama.cpp server", 36);
        add_line("  /clear                delete chat history", 36);
        add_line("  /quit                 exit the app", 36);
        add_line("", 37);
        add_line("Keys:", 33, true);
        add_line("  ENTER                 send message", 36);
        add_line("  CTRL+C                exit the app", 36);
        add_line("  ←/→                   move cursor in the input line", 36);
        add_line("  ↑/↓                   previous/next input (history)", 36);
        add_line("  HOME/END, CTRL+A/E    cursor to start/end of input", 36);
        add_line("  CTRL+K/U/W            delete to end / clear line / delete word", 36);
        add_line("  DEL                   delete codepoint at cursor", 36);
        return;
    }
    if (cmd == "/quit" || cmd == "/q" || cmd == "/exit") {
        g_running = 0;
        return;
    }
    if (cmd == "/clear") {
        g_lines.clear();
        g_cur_line = std::string::npos;
        g_cur_reason_line = std::string::npos;
        g_messages.clear();
        return;
    }
    if (cmd == "/tools") { cmd_tools(); return; }
    if (cmd == "/props") { cmd_props(); return; }
    if (cmd == "/metrics") { cmd_metrics(); return; }
    if (cmd == "/connect") {
        std::string err;
        if (do_connect(err)) {
            add_line("Connected: " + g_url, 32);
        } else {
            add_line("Connection failed: " + err, 31);
        }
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
    std::string text = g_input;
    g_input.clear();
    g_input_pos = 0;
    g_hist_idx = -1;
    if (text.empty()) return;

    if (text[0] == '/') {
        run_command(text);
        return;
    }
    if (!g_connected) {
        add_line("Not connected. Run /connect to (re)connect.", 31);
        return;
    }
    if (g_busy.load()) {
        add_line("Busy - please wait for the current response.", 33);
        return;
    }

    g_history.push_back(text);
    add_line("You: " + text, 36, true);
    mj::Value msg = mj::mkObj();
    msg["role"] = mj::mkStr("user");
    msg["content"] = mj::mkStr(text);
    g_messages.push_back(msg);

    g_cur_line = std::string::npos;
    g_busy = true;
    g_abort = false;
    // wait for the old worker to finish before assigning a new thread
    // (assigning to a joinable thread would otherwise trigger terminate/abort)
    if (g_worker.joinable()) g_worker.join();
    g_worker = std::thread(chat_worker);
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
    size_t pos = g_input_pos + 1; // naechster Codepoint, dann auf seine Grenze springen
    while (pos < g_input.size() && ((unsigned char)g_input[pos] & 0xC0) == 0x80) pos++;
    g_input_pos = pos;
}

static void cur_home() { g_input_pos = 0; }
static void cur_end() { g_input_pos = g_input.size(); }

static void delete_word_left() {
    if (g_input_pos == 0) return;
    size_t end = g_input_pos;
    size_t pos = end;
    while (pos > 0 && g_input[pos - 1] == ' ') pos--; // trailing spaces
    while (pos > 0 && g_input[pos - 1] != ' ') pos--; // word
    g_input.erase(pos, end - pos);
    g_input_pos = pos;
}

static void handle_keys(const std::string& data) {
    for (size_t i = 0; i < data.size(); i++) {
        unsigned char c = (unsigned char)data[i];
        if (c == 27) { // ESC: CSI sequences (arrows, Home/End, Delete, ...)
            if (i + 1 < data.size() && data[i + 1] == '[') {
                size_t j = i + 2;
                while (j < data.size() && data[j] >= 0x30 && data[j] <= 0x3F) j++; // parameter bytes
                if (j < data.size()) {
                    char fin = data[j];
                    std::string params(data, i + 2, j - (i + 2));
                    if (fin == 'A') hist_prev();
                    else if (fin == 'B') hist_next();
                    else if (fin == 'C') cur_right();
                    else if (fin == 'D') cur_left();
                    else if (fin == 'H') cur_home();
                    else if (fin == 'F') cur_end();
                    else if (fin == '~' && params == "3") { // DEL: codepoint at cursor
                        size_t len = 1;
                        while (g_input_pos + len < g_input.size() &&
                               ((unsigned char)g_input[g_input_pos + len] & 0xC0) == 0x80) len++;
                        if (g_input_pos < g_input.size()) g_input.erase(g_input_pos, len);
                    }
                    i = j;
                }
            }
            continue;
        }
        if (c == 3) { // Ctrl+C: exit the app
            g_abort = true;
            g_running = 0;
            continue;
        }
        if (c == 1) { g_input_pos = 0; continue; }                  // Ctrl+A: cursor to start
        if (c == 5) { g_input_pos = g_input.size(); continue; }     // Ctrl+E: cursor to end
        if (c == 11) { g_input.resize(g_input_pos); continue; }     // Ctrl+K: delete to end
        if (c == 21) { g_input.clear(); g_input_pos = 0; continue; } // Ctrl+U: clear line
        if (c == 23) { delete_word_left(); continue; }              // Ctrl+W: delete word
        if (c == 4) { // Ctrl+D
            if (g_input.empty() && !g_busy.load()) g_running = 0;
            continue;
        }
        if (c == 12) { // Ctrl+L: redraw
            continue;
        }
        if (c == 13 || c == 10) {
            submit();
            continue;
        }
        if (c == 127 || c == 8) { // Backspace: delete codepoint before cursor
            if (g_input_pos > 0) {
                cur_left();
                size_t len = 1;
                while (g_input_pos + len < g_input.size() &&
                       ((unsigned char)g_input[g_input_pos + len] & 0xC0) == 0x80) len++;
                g_input.erase(g_input_pos, len);
            }
            continue;
        }
        if (c >= 32 || c >= 128) {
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
    if (e.kind == "tool") {
        add_line("Tool call: " + e.text, 33, true);
        return;
    }
    if (e.kind == "toolres") {
        std::string t = e.text;
        if (t.size() > 600) t = t.substr(0, 600) + " ... (truncated)";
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
            snprintf(buf, sizeof(buf), ("%.*f"), prec, v->as_number());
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
        "\n"
        "  /help                 show help\n"
        "  /tools                show tools\n"
        "  /props                show props\n"
        "  /metrics              show metrics\n"
        "  /connect              reconnect to llama.cpp server\n"
        "  /clear                delete chat history\n"
        "  /quit                 exit the app\n"
        "\n"
        "Keys:\n"
        "\n"
        "  ENTER                 send message\n"
        "  CTRL+C                exit the app\n"
        "  ←/→                   move cursor in the input line\n"
        "  ↑/↓                   previous/next input (history)\n"
        "  HOME/END, CTRL+A/E    cursor to start/end of input\n"
        "  CTRL+K/U/W            delete to end / clear line / delete word\n"
        "  DEL                   delete codepoint at cursor\n"
    );
}

int main(int argc, char** argv) {
    for (int i = 1; i < argc; i++) {
        if (std::strcmp(argv[i], "--help") == 0 || std::strcmp(argv[i], "-h") == 0) {
            print_usage();
            return 0;
        }
    }
    if (const char* u = std::getenv("LLAMA_TUI_URL")) g_url = u;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] != '-') { g_url = argv[i]; break; }
    }
    // remove trailing slash
    while (g_url.size() > 1 && g_url.back() == '/') g_url.pop_back();
    if (g_url.compare(0, 7, "http://") != 0) {
        fprintf(stderr, "Invalid URL: %s (only http:// is supported)\n", g_url.c_str());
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
        const char* seq = "\x1b[?1049h\x1b[?25l\x1b[2J";
        fwrite(seq, 1, std::strlen(seq), stdout);
        fflush(stdout);
    }

    std::string err;
    if (do_connect(err)) {
        // Modell und Tool-Anzahl stehen bereits in der Top-Bar -> hier nur ergänzen
        add_line("Connected: " + g_url +
                 (!g_build_info.empty() ? (" · build " + g_build_info) : "") +
                 " · " + std::to_string(g_total_slots) + " slots" +
                 " · n_ctx " + std::to_string(g_n_ctx), 32);
        add_line("/help for commands · ENTER send · CTRL+C exit", 90);
    } else {
        add_line("Connection failed: " + err, 31);
        add_line("Is llama-server running? Set the URL via LLAMA_TUI_URL, then /connect.", 90);
    }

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
                g_running = false;
            }
        }
        if (g_resized) {
            g_resized = 0;
            dirty = true;
        }
        Event e;
        while (pop_event(e)) {
            apply_event(e);
            dirty = true;
        }
        if (dirty) render();
    }

    // clean shutdown
    g_abort = true;
    if (g_worker.joinable()) g_worker.join();
    {
        const char* seq = "\x1b[0m\x1b[?25h\x1b[?1049l";
        fwrite(seq, 1, std::strlen(seq), stdout);
        fflush(stdout);
    }
    return 0;
}