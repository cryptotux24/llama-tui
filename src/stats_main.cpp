// llama-stats - a read-only TUI dashboard for llama.cpp's llama-server.
//
// Unix philosophy: do one thing (show server status/performance), do it
// well, and compose - pipe --json into jq, --plain into scripts, --watch
// like watch(1). It never mutates server state.
//
// Data sources: GET /health /props /slots /metrics /lora-adapters
//
// C++17, no external dependencies.

#include "stats.hpp"
#include "render.hpp"
#include "tui.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <fstream>
#include <unistd.h>
#include <chrono>
#include <thread>

namespace {

    const char* VERSION = "1.0.0";

    // Pretty-printer on top of mj::Value (mj::dump is compact only).
    void dump_pretty_into(const mj::Value& v, std::string& out, int indent_size, int depth) {
        std::string pad(indent_size * depth, ' ');
        std::string pad1(indent_size * (depth + 1), ' ');
        switch (v.type) {
            case mj::Type::Array: {
                if (v.arr.empty()) { out += "[]"; break; }
                out += "[\n";
                for (size_t k = 0; k < v.arr.size(); k++) {
                    if (k) out += ",\n";
                    out += pad1;
                    dump_pretty_into(v.arr[k], out, indent_size, depth + 1);
                }
                out += "\n" + pad + "]";
                break;
            }
            case mj::Type::Object: {
                if (v.obj.empty()) { out += "{}"; break; }
                out += "{\n";
                for (size_t k = 0; k < v.obj.size(); k++) {
                    if (k) out += ",\n";
                    out += pad1;
                    mj::dump_str(v.obj[k].first, out);
                    out += ": ";
                    dump_pretty_into(v.obj[k].second, out, indent_size, depth + 1);
                }
                out += "\n" + pad + "}";
                break;
            }
            default:
                if (v.type == mj::Type::Number) {
                    mj::dump_number(v, out);
                } else if (v.type == mj::Type::String) {
                    mj::dump_str(v.str, out);
                } else {
                    mj::dump_into(v, out);
                }
        }
    }

    std::string dump_pretty(const mj::Value& v) {
        std::string out;
        dump_pretty_into(v, out, 2, 0);
        return out;
    }

    void usage(FILE* out) {
        fprintf(out,
                "llama-stats %s - TUI dashboard for llama.cpp servers (read-only)\n"
                "\n"
                "Usage: llama-stats [options] [URL]\n"
                "\n"
                "Options:\n"
                "  URL              server URL (default: $LLAMA_STATS_URL or http://127.0.0.1:8080)\n"
                "  --url URL        same as the positional URL\n"
                "  --interval S     polling interval in seconds (default 1.0)\n"
                "  --window S       sliding window for live token rates (default 3.0)\n"
                "  --timeout S      HTTP timeout in seconds (default 5)\n"
                "  --api-key-file F read the bearer token from file F (first line)\n"
                "                   (or set $LLAMA_STATS_API_KEY; a bare --api-key is\n"
                "                   rejected because argv is visible in the process list)\n"
                "  --json           print one JSON snapshot and exit (pipe into jq)\n"
                "  --plain          print one plain-text snapshot and exit\n"
                "  --watch          print plain-text snapshots every --interval (like watch)\n"
                "  --no-color       disable ANSI colors\n"
                "  -h, --help       show this help and exit\n"
                "  -V, --version    show version and exit\n"
                "\n"
                "If stdout is not a terminal and no mode is given, a single plain-text\n"
                "snapshot is printed - so `llama-stats URL | grep tok` just works.\n"
                "\n"
                "Endpoints used: GET /health /props /slots /metrics /lora-adapters.\n"
                "/metrics requires the server to run with --metrics; everything else works\n"
                "without it. The tool never writes to the server.\n"
                "\n"
                "Exit status: 0 ok, 1 server unreachable, 2 usage error.\n",
                VERSION);
    }

    // Read the bearer token from a file (first line, trailing whitespace
    // stripped). The key then never appears in argv, which is visible to other
    // local users via the process list.
    bool read_api_key_file(const std::string& path, std::string& key, std::string& err) {
        std::ifstream f(path);
        if (!f) { err = "cannot open API key file: " + path; return false; }
        if (!std::getline(f, key)) { err = "cannot read API key file: " + path; return false; }
        while (!key.empty() && (key.back() == '\n' || key.back() == '\r' ||
                                key.back() == ' ' || key.back() == '\t')) key.pop_back();
        if (key.empty()) { err = "API key file is empty: " + path; return false; }
        return true;
    }

    struct Options {
        std::string url;
        std::string api_key;
        double interval = 1.0;
        double window = 3.0;
        long timeout = 5;
        bool json = false;
        bool plain = false;
        bool watch = false;
        bool color = true;
    };

    bool parse_args(int argc, char** argv, Options& o, std::string& err) {
        // Env defaults.
        if (const char* e = getenv("LLAMA_STATS_URL")) o.url = e;
        if (const char* e = getenv("LLAMA_STATS_API_KEY")) o.api_key = e;
        if (o.url.empty()) o.url = "http://127.0.0.1:8080";
            bool url_from_cli = false; // a URL given as argument overrides the env default

            for (int i = 1; i < argc; i++) {
                std::string a = argv[i];
                auto need_value = [&](const char* name) -> const char* {
                    if (i + 1 >= argc) {
                        err = std::string("option ") + name + " requires a value";
                        return nullptr;
                    }
                    return argv[++i];
                };
                if (a == "-h" || a == "--help") { usage(stdout); exit(0); }
                if (a == "-V" || a == "--version") { printf("llama-stats %s\n", VERSION); exit(0); }
                else if (a == "--url") { const char* v = need_value("--url"); if (!v) return false; o.url = v; url_from_cli = true; }
                else if (a == "--api-key") {
                    // Refuse: argv is world-readable via the process list, so a
                    // key passed here leaks to other local users.
                    err = "--api-key is not accepted (it would be visible in the process list); "
                          "use --api-key-file PATH or the LLAMA_STATS_API_KEY environment variable";
                    return false;
                }
                else if (a == "--api-key-file") {
                    const char* v = need_value("--api-key-file"); if (!v) return false;
                    if (!read_api_key_file(v, o.api_key, err)) return false;
                }
                else if (a == "--interval") {
                    const char* v = need_value("--interval"); if (!v) return false;
                    o.interval = atof(v);
                    if (o.interval < 0.1) { err = "--interval must be >= 0.1"; return false; }
                }
                else if (a == "--window") {
                    const char* v = need_value("--window"); if (!v) return false;
                    o.window = atof(v);
                    if (o.window < 0.5) { err = "--window must be >= 0.5"; return false; }
                }
                else if (a == "--timeout") {
                    const char* v = need_value("--timeout"); if (!v) return false;
                    o.timeout = atol(v);
                    if (o.timeout < 1) { err = "--timeout must be >= 1"; return false; }
                }
                else if (a == "--json") o.json = true;
                else if (a == "--plain") o.plain = true;
                else if (a == "--watch") o.watch = true;
                else if (a == "--no-color") o.color = false;
                else if (!a.empty() && a[0] == '-') { err = "unknown option: " + a; return false; }
                else {
                    if (url_from_cli) {
                        err = "more than one URL given";
                        return false;
                    }
                    o.url = a;
                    url_from_cli = true;
                }
            }
            return true;
    }

    // One-shot plain-text snapshot.
    int print_plain(Collector& c, const Options& o) {
        Snapshot s = c.collect();
        RenderOpts ro;
        ro.url = o.url;
        ro.interval = o.interval;
        ro.color = false;
        ro.show_footer = false;
        printf("%s", build_frame(s, ro).c_str());
        return s.reachable ? 0 : 1;
    }

} // namespace

int main(int argc, char** argv) {
    Options o;
    std::string err;
    if (!parse_args(argc, argv, o, err)) {
        fprintf(stderr, "llama-stats: %s\n", err.c_str());
        fprintf(stderr, "try 'llama-stats --help'\n");
        return 2;
    }

    http_set_connect_timeout(o.timeout);
    Collector collector(o.url, o.api_key, o.timeout, o.window);

    // Mode selection: explicit flags win; otherwise TUI on a terminal,
    // plain snapshot when piped (the Unix way).
    bool tty = isatty(STDOUT_FILENO) != 0;
    if (!o.json && !o.plain && !o.watch && !tty) o.plain = true;

    if (o.json) {
        Snapshot s = collector.collect();
        printf("%s\n", dump_pretty(s.to_json(o.url)).c_str());
        return s.reachable ? 0 : 1;
    }
    if (o.plain) {
        return print_plain(collector, o);
    }
    if (o.watch) {
        for (;;) {
            Snapshot s = collector.collect();
            RenderOpts ro;
            ro.url = o.url;
            ro.interval = o.interval;
            ro.color = o.color;
            ro.show_footer = false;
            // Clear like watch(1), then print.
            fputs("\x1b[H\x1b[2J", stdout);
            fputs(build_frame(s, ro).c_str(), stdout);
            fflush(stdout);
            std::this_thread::sleep_for(std::chrono::duration<double>(o.interval));
        }
    }
    return run_tui(collector, o.url, o.interval, o.color);
}
