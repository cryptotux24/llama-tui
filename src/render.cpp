#include "render.hpp"
#include "sanitize.hpp"

#include <cstdio>
#include <ctime>
#include <algorithm>

namespace {

    struct Painter {
        bool color;
        std::string paint(const std::string& code, const std::string& text) const {
            if (!color || code.empty()) return text;
            return "\x1b[" + code + "m" + text + "\x1b[0m";
        }
        std::string green(const std::string& t) const { return paint("32;1", t); }
        std::string yellow(const std::string& t) const { return paint("33;1", t); }
        std::string red(const std::string& t) const { return paint("31;1", t); }
        std::string cyan(const std::string& t) const { return paint("36;1", t); }
        std::string bold(const std::string& t) const { return paint("1", t); }
        std::string dim(const std::string& t) const { return paint("2", t); }
        std::string label(const std::string& t) const { return paint("36", t); }
    };

    // Length in display columns: ANSI escape sequences do not count, and
    // multi-byte UTF-8 counts once per code point (not per byte).
    size_t visible_len(const std::string& s) {
        size_t n = 0;
        for (size_t i = 0; i < s.size();) {
            unsigned char c = (unsigned char)s[i];
            if (c == '\x1b') {
                size_t j = s.find('m', i);
                if (j != std::string::npos) { i = j + 1; continue; }
                i++;
            } else if (c < 0x80) {
                n++;
                i++;
            } else if ((c & 0xC0) != 0x80) {
                n++; // start of a multi-byte sequence
                i++;
                while (i < s.size() && ((unsigned char)s[i] & 0xC0) == 0x80) i++; // continuation bytes
            } else {
                i++; // stray continuation byte
            }
        }
        return n;
    }

    std::string pad_right(const std::string& s, size_t w) {
        size_t len = visible_len(s);
        if (len <= w) return s + std::string(w - len, ' ');
        // Truncate at w display columns, cutting between code points.
        size_t cols = 0, i = 0;
        while (i < s.size() && cols < w) {
            unsigned char c = (unsigned char)s[i];
            if (c == '\x1b') {
                size_t j = s.find('m', i);
                i = (j == std::string::npos) ? s.size() : j + 1;
                continue;
            }
            size_t cp_len = 1;
            if ((c & 0xE0) == 0xC0) cp_len = 2;
            else if ((c & 0xF0) == 0xE0) cp_len = 3;
            else if ((c & 0xF8) == 0xF0) cp_len = 4;
            cols++;
            i += cp_len;
        }
        return s.substr(0, i);
    }

    // Right-align: pad on the left up to w display columns.
    std::string pad_left(const std::string& s, size_t w) {
        size_t len = visible_len(s);
        if (len >= w) return s;
        return std::string(w - len, ' ') + s;
    }

    // Horizontal rule.
    std::string rule(int width, const Painter& P) {
        std::string s;
        for (int i = 0; i < std::max(0, width); i++) s += "\xe2\x94\x80"; // ─
        return P.dim(s);
    }

    // Section separator: ── TITLE ──────────────── [right tag]
    std::string section(const std::string& title, int width, const Painter& P,
                        const std::string& right = "") {
        const std::string dash = "\xe2\x94\x80"; // ─
        std::string out = dash + " " + title + " ";
        if (!right.empty()) {
            std::string rtag = " " + right + " ";
            while ((int)visible_len(out) + (int)visible_len(rtag) < width) out += dash;
            out += rtag;
        } else {
            while ((int)visible_len(out) < width) out += dash;
        }
        return P.dim(out);
                        }

                        // Progress bar: filled blocks + light shade, colored by load.
                        std::string bar(double frac, int width, const Painter& P, bool alarm = true) {
                            frac = std::min(1.0, std::max(0.0, frac));
                            int filled = (int)(frac * width + 0.5);
                            std::string fill = "\xe2\x96\x88";   // █
                            std::string empty = "\xe2\x96\x91";  // ░
                            std::string s;
                            for (int i = 0; i < width; i++) s += i < filled ? fill : empty;
                            if (!alarm) return P.dim(s); // high-water mark: informational, never red
                            if (frac >= 0.9) return P.red(s);
                            if (frac >= 0.7) return P.yellow(s);
                            return P.green(s);
                        }

                        // 1 -> "1", 1.5 -> "1.5", 0.25 -> "0.25" (no trailing zeros).
                        std::string fmt_double(double v) {
                            char buf[32];
                            snprintf(buf, sizeof(buf), "%.2f", v);
                            std::string s = buf;
                            while (!s.empty() && s.back() == '0') s.pop_back();
                            if (!s.empty() && s.back() == '.') s.pop_back();
                            return s.empty() ? "0" : s;
                        }

                        std::string now_hms() {
                            time_t t = time(nullptr);
                            struct tm tm;
                            localtime_r(&t, &tm);
                            char buf[16];
                            strftime(buf, sizeof(buf), "%H:%M:%S", &tm);
                            return buf;
                        }

                        std::string basename_of(const std::string& path) {
                            size_t slash = path.rfind('/');
                            return slash == std::string::npos ? path : path.substr(slash + 1);
                        }

                        // One "label value" line of a panel. Label column is 9 wide.
                        std::string kv(const std::string& label, const std::string& value, const Painter& P) {
                            return "  " + P.label(pad_right(label, 9)) + " " + value;
                        }

} // namespace

std::string build_frame(const Snapshot& s, const RenderOpts& o) {
    Painter P{o.color};
    int W = std::max(20, o.width);
    int H = o.height > 0 ? o.height : 24;

    long busy = 0;
    for (const SlotInfo& si : s.slots) if (si.is_processing) busy++;

    // Lines are collected in order; each carries an "optional" flag. Every
    // line is clamped to W display columns at the end, so nothing ever wraps
    // - regardless of terminal width. Optional lines (cumulative stats) are
    // dropped first when the terminal is too short.
    std::vector<std::pair<bool, std::string>> lines;
    auto req = [&](const std::string& l) { lines.push_back({false, l}); };
    auto opt = [&](const std::string& l) { lines.push_back({true, l}); };

    // ---- header ---------------------------------------------------------
    std::string state;
    if (!s.reachable) {
        state = P.red("\xe2\x97\x8f DOWN"); // ●
    } else if (s.loading) {
        state = P.yellow("\xe2\x97\x8f LOADING");
    } else if (s.is_sleeping) {
        state = P.cyan("\xe2\x97\x8f SLEEPING");
    } else {
        state = P.green("\xe2\x97\x8f OK");
    }
    if (s.has_slots && !s.slots.empty() && busy > 0 && W >= 60) {
        state += P.dim(" \xc2\xb7 ") + P.green(std::to_string(busy) + "/" +
        std::to_string(s.slots.size()) + " busy");
    }

    std::string title = P.bold(" llama-stats") + "  " + P.dim(o.url);
    std::string right = state + (o.paused ? " " + P.yellow("[paused]") : "") +
    "  " + P.dim(now_hms());
    int gap = W - (int)(visible_len(title) + visible_len(right));
    if (gap < 1) {
        req(title);
        req(right);
    } else {
        req(title + std::string(gap - 1, ' ') + right);
    }
    req(rule(W, P));

    // ---- unreachable: big friendly error --------------------------------
    if (!s.reachable) {
        req(" " + P.red("\xe2\x9c\x97 unreachable") + "  " +
        (s.error.empty() ? "server not reachable" : sanitize_text(s.error)));
        req(" " + P.dim("is the server running? try:  curl " + o.url + "/health"));
        if (o.show_footer) {
            req(P.dim(" q quit \xc2\xb7 r retry \xc2\xb7 h help"));
        }
        std::string out;
        int row = 1;
        for (const auto& l : lines) {
            if (o.position) out += "\x1b[" + std::to_string(row) + ";1H";
            out += pad_right(l.second, W);
            if (!o.position) out += "\n";
            row++;
        }
        return out;
    }

    // ---- SERVER section --------------------------------------------------
    req(section("SERVER", W, P));
    if (s.has_props) {
        // Server-supplied strings go through the sanitiser: a hostile server
        // must not be able to emit terminal control sequences here.
        req(kv("model", s.model_path.empty() ? "?" : sanitize_text(basename_of(s.model_path)), P));
        std::string build = s.build_info.empty() ? "-" : sanitize_text(s.build_info);
        if (s.total_slots > 0) build += "  \xc2\xb7  " + std::to_string(s.total_slots) + " slots";
        if (s.n_ctx > 0) build += "  \xc2\xb7  n_ctx " + fmt_num((double)s.n_ctx);
        if (s.has_lora) build += "  \xc2\xb7  lora " + std::to_string(s.lora_count);
        req(kv("build", build, P));
    } else {
        req(kv("model", P.yellow("(no /props: " +
        (s.props_error.empty() ? "unavailable" : sanitize_text(s.props_error)) + ")"), P));
    }

    // Uptime: exact tool uptime (seconds since llama-stats started).
    req(kv("up", fmt_duration(s.tool_uptime), P));

    // ---- LIVE section ----------------------------------------------------
    // Always present: the live rate is computed from /slots and works even
    // without --metrics. Cumulative stats are added when /metrics responds.
    req(section("LIVE", W, P));

    // generation throughput: cumulative (needs --metrics) + live rate
    std::string gen;
    if (s.has_metrics && s.gen_tps_avg > 0.0) {
        gen += P.bold(fmt_tok_s(s.gen_tps_avg)) + "  ";
    }
    if (s.has_live) {
        gen += P.dim("live ") + P.green(fmt_tok_s(s.live_tps));
    } else if (gen.empty()) {
        gen = P.dim("-");
    }
    req(kv("gen", gen, P));

    // These counters come from /metrics only; without --metrics they are
    // unknown, and showing "0" would be wrong.
    if (s.has_metrics) {
        req(kv("req", fmt_num(s.requests_processing) + " processing  \xc2\xb7  " +
        fmt_num(s.requests_deferred) + " deferred", P));
    } else {
        req(kv("req", P.dim("-  (needs --metrics)"), P));
    }

    if (s.has_metrics) {
        req(kv("prompt", fmt_tok_s(s.prompt_tps_avg), P));

        // Context high-water mark: largest n_tokens any slot has reached since
        // server start (llamacpp:n_tokens_max). NOT the current fill level -
        // that is the CTX USED column in the SLOTS table below.
        if (s.n_ctx > 0) {
            double frac = s.n_tokens_max / (double)s.n_ctx;
            char pct[16];
            snprintf(pct, sizeof(pct), "%3.0f%%", 100.0 * frac);
            req(kv("ctx peak", fmt_num(s.n_tokens_max) + " / " + fmt_num((double)s.n_ctx) +
            "  " + bar(frac, 12, P, false) + " " + pct +
            P.dim("  since start"), P));
        } else {
            req(kv("ctx peak", fmt_num(s.n_tokens_max) + P.dim("  since start"), P));
        }

        char buf[128];
        snprintf(buf, sizeof(buf), "%.1f s", s.tokens_predicted_seconds_total);
        std::string gen_time = buf;
        snprintf(buf, sizeof(buf), "%.1f s", s.prompt_seconds_total);
        opt(kv("totals", fmt_num(s.tokens_predicted_total) + " gen tok / " + gen_time +
        "  \xc2\xb7  " + fmt_num(s.prompt_tokens_total) + " prompt tok / " + buf, P));

        snprintf(buf, sizeof(buf), "%.2f busy slots/decode", s.n_busy_slots_per_decode);
        opt(kv("decodes", fmt_num(s.n_decode_total) + "  \xc2\xb7  " + buf, P));

        if (s.spec_draft_total > 0.0) {
            char pct[32];
            snprintf(pct, sizeof(pct), "%.1f%%", 100.0 * s.spec_accept_ratio);
            opt(kv("spec", fmt_num(s.spec_accepted_total) + " / " +
            fmt_num(s.spec_draft_total) + " accepted (" + pct + ")  \xc2\xb7  " +
            fmt_num(s.spec_drafts_total) + " verifications", P));
        }
    } else {
        opt("  " + P.dim("--metrics enables cumulative stats; "
        "live rate works without --metrics"));
    }

    // ---- SLOTS section ---------------------------------------------------
    req(section("SLOTS", W, P));
    if (!s.has_slots) {
        req("  " + P.dim("(no /slots: " +
        (s.slots_error.empty() ? "unavailable" : sanitize_text(s.slots_error)) + ")"));
    } else if (s.slots.empty()) {
        req("  " + P.dim("(no slots)"));
    } else {
        // Table layout adapts to the terminal width:
        //   full    (W >= 72): # STATE DECODED REMAIN CTX USED LIVE   (67 cols)
        //   compact (W >= 52): # STATE DECODED CTX USED LIVE          (52 cols)
        //   minimal (W <  52): # STATE DECODED LIVE                   (35 cols)
        bool full = W >= 72;
        bool compact = !full && W >= 52;
        int bar_w = full ? 12 : 8;

        if (full) {
            req("  " + P.dim(pad_right("#", 2) + "  " + pad_right("STATE", 7) + " " +
            pad_left("DECODED", 10) + " " + pad_left("REMAIN", 8) + "  " +
            pad_right("CTX USED", 17) + "  " + pad_left("LIVE", 12)));
        } else if (compact) {
            req("  " + P.dim(pad_right("#", 2) + "  " + pad_right("STATE", 7) + " " +
            pad_left("DECODED", 9) + "  " +
            pad_right("CTX USED", bar_w + 5) + "  " + pad_left("LIVE", 11)));
        } else {
            req("  " + P.dim(pad_right("#", 2) + " " + pad_right("STATE", 7) + " " +
            pad_left("DECODED", 9) + "  " + pad_left("LIVE", 11)));
        }

        for (const SlotInfo& si : s.slots) {
            std::string state_str = si.is_processing
            ? P.green(pad_right("\xe2\x97\x8f busy", 7))  // ●
            : P.dim(pad_right("\xe2\x97\x8b idle", 7));   // ○
            long ctx_max = si.n_ctx > 0 ? si.n_ctx : (s.n_ctx > 0 ? s.n_ctx : 1);
            // Context usage = prompt tokens + tokens decoded so far.
            long ctx_used = si.n_prompt_tokens + si.n_decoded;
            double frac = (double)ctx_used / (double)ctx_max;
            char pct[8];
            snprintf(pct, sizeof(pct), "%3.0f%%", 100.0 * frac);
            std::string ctx_cell = bar(frac, bar_w, P) + " " + pct;
            std::string decoded = fmt_num((double)si.n_decoded);
            std::string remain = (si.is_processing && si.n_remain >= 0)
            ? fmt_num((double)si.n_remain) : "-";
            std::string live = (si.is_processing && si.live_tps > 0.0)
            ? P.green(fmt_tok_s(si.live_tps)) : "-";
            if (!si.is_processing) {
                // Idle slot: last values shown dimmed, no live rate.
                decoded = P.dim(decoded);
                ctx_cell = P.dim(ctx_cell);
                live = P.dim(live);
            }
            std::string line = "  " + pad_left(std::to_string(si.id), 2) + "  " + state_str + " ";
            if (full) {
                line += pad_left(decoded, 10) + " " + pad_left(remain, 8) + "  " +
                pad_right(ctx_cell, 17) + "  " + pad_left(live, 12);
            } else if (compact) {
                line += pad_left(decoded, 9) + "  " + pad_right(ctx_cell, bar_w + 5) + "  " +
                pad_left(live, 11);
            } else {
                line += pad_left(decoded, 9) + "  " + pad_left(live, 11);
            }
            req(line);
        }
    }

    // ---- footer ----------------------------------------------------------
    if (o.show_footer) {
        // Optional: on very short terminals the footer is dropped before
        // anything else structural.
        opt(rule(W, P));
        opt(P.dim(" q quit \xc2\xb7 r refresh \xc2\xb7 p pause \xc2\xb7 h help \xc2\xb7 poll " +
        fmt_double(o.interval) + "s"));
    }

    // ---- height budget: drop optional lines until the frame fits ---------
    // (TUI only; plain/json output always prints everything.)
    if (o.show_footer) {
        while ((int)lines.size() + 1 > H) {
            int idx = -1;
            for (int i = (int)lines.size() - 1; i >= 0; i--) {
                if (lines[i].first) { idx = i; break; }
            }
            if (idx < 0) break; // nothing optional left to drop
            lines.erase(lines.begin() + idx);
        }
    }

    // ---- assemble: clamp every line to the terminal width ----------------
    std::string out;
    int row = 1;
    for (const auto& l : lines) {
        if (o.position) out += "\x1b[" + std::to_string(row) + ";1H";
        out += pad_right(l.second, W);
        if (!o.position) out += "\n";
        row++;
    }
    return out;
}

int help_box_width(int term_width) {
    return std::min(60, std::max(30, term_width - 2));
}

std::string build_help(const RenderOpts& o) {
    Painter P{o.color};
    int bw = help_box_width(o.width);
    const std::string hz = "\xe2\x94\x80";   // ─
    const std::string vt = "\xe2\x94\x82";   // │
    std::string out;

    // One bordered content row (clamped so the border never breaks).
    auto row = [&](const std::string& content) {
        std::string c = content;
        if (visible_len(c) > (size_t)(bw - 2)) c = pad_right(c, bw - 2);
        out += vt + c;
        int pad = bw - 2 - (int)visible_len(c);
        for (int i = 0; i < pad; i++) out += " ";
        out += vt + "\n";
    };

    // Top border with embedded title.
    std::string top = "\xe2\x94\x8c" + hz + " llama-stats keys "; // ┌
    while ((int)visible_len(top) < bw - 1) top += hz;
    top += "\xe2\x94\x90"; // ┐
    out += P.dim(top) + "\n";

    row("");
    // Keys: cyan key column, dim description.
    row("   " + P.cyan(pad_right("q, Ctrl-C", 14)) + P.dim("quit"));
    row("   " + P.cyan(pad_right("r", 14)) + P.dim("refresh now"));
    row("   " + P.cyan(pad_right("p", 14)) + P.dim("pause / resume polling"));
    row("   " + P.cyan(pad_right("h, ?", 14)) + P.dim("toggle this help"));
    row("");
    // Facts: label column (13), space, dim value.
    row("   " + P.label(pad_right("data sources", 13)) + P.dim(" /health /props /slots"));
    row("   " + P.label(pad_right("", 13)) + P.dim(" /metrics /lora-adapters"));
    row("   " + P.label(pad_right("read-only", 13)) + P.dim(" never modifies state"));
    row("   " + P.label(pad_right("pipe-friendly", 13)) + P.dim(" --json --plain --watch"));
    row("");

    // Bottom border.
    std::string bottom = "\xe2\x94\x94"; // └
    for (int i = 0; i < bw - 2; i++) bottom += hz;
    bottom += "\xe2\x94\x98"; // ┘
    out += P.dim(bottom) + "\n";
    return out;
}
