#include "tui.hpp"
#include "stats.hpp"
#include "render.hpp"

#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <signal.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <chrono>

namespace {

    volatile sig_atomic_t g_quit = 0;
    volatile sig_atomic_t g_winsize = 0;

    void on_int(int) { g_quit = 1; }
    void on_winch(int) { g_winsize = 1; }

    // Restores the terminal on any exit path.
    struct TerminalGuard {
        termios saved;
        bool ok = false;
        TerminalGuard() {
            if (tcgetattr(STDIN_FILENO, &saved) == 0) {
                ok = true;
                termios raw = saved;
                cfmakeraw(&raw);
                tcsetattr(STDIN_FILENO, TCSANOW, &raw);
                // Enter alternate screen, hide cursor.
                write(STDOUT_FILENO, "\x1b[?1049h\x1b[?25l", 14);
            }
        }
        ~TerminalGuard() {
            if (!ok) return;
            tcsetattr(STDIN_FILENO, TCSANOW, &saved);
            // Leave alternate screen, show cursor.
            write(STDOUT_FILENO, "\x1b[?25h\x1b[?1049l", 14);
        }
    };

    void get_size(int& w, int& h) {
        struct winsize ws;
        w = 80;
        h = 24;
        if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
            w = ws.ws_col;
            h = ws.ws_row;
        }
    }

    void write_all(const std::string& s) {
        size_t sent = 0;
        while (sent < s.size()) {
            ssize_t n = write(STDOUT_FILENO, s.data() + sent, s.size() - sent);
            if (n <= 0) break;
            sent += (size_t)n;
        }
    }

} // namespace

int run_tui(Collector& collector, const std::string& url, double interval, bool color) {
    struct sigaction sa_int, sa_winch;
    memset(&sa_int, 0, sizeof(sa_int));
    sa_int.sa_handler = on_int;
    sigaction(SIGINT, &sa_int, nullptr);
    memset(&sa_winch, 0, sizeof(sa_winch));
    sa_winch.sa_handler = on_winch;
    sa_winch.sa_flags = SA_RESTART;
    sigaction(SIGWINCH, &sa_winch, nullptr);

    TerminalGuard term;

    bool paused = false;
    bool show_help = false;
    Snapshot snap;
    int last_w = 0, last_h = 0;

    auto draw = [&]() {
        int w, h;
        get_size(w, h);
        last_w = w;
        last_h = h;
        RenderOpts o;
        o.url = url;
        o.interval = interval;
        o.paused = paused;
        o.color = color;
        o.width = w;
        o.height = h;
        o.position = true; // explicit cursor addressing for every line
        std::string frame = "\x1b[2J\x1b[H" + build_frame(snap, o);
        if (show_help) {
            // Centered help box. Every line is placed with explicit cursor
            // addressing (LF semantics differ between terminals and shred
            // partial-width lines), and the rows behind the box are erased
            // first so the stats don't bleed through around it.
            std::string help = build_help(o);
            std::vector<std::string> hlines;
            size_t start = 0;
            while (true) {
                size_t nl = help.find('\n', start);
                if (nl == std::string::npos) {
                    if (start < help.size()) hlines.push_back(help.substr(start));
                    break;
                }
                hlines.push_back(help.substr(start, nl - start));
                start = nl + 1;
            }
            int nlines = (int)hlines.size();
            int bw = help_box_width(w);
            int top = std::max(1, (h - nlines) / 2);
            int left = std::max(1, (w - bw) / 2 + 1);
            // Erase the full rows behind the box.
            for (int i = 0; i < nlines; i++) {
                frame += "\x1b[" + std::to_string(top + i) + ";1H" +
                         std::string(w, ' ');
            }
            // Draw the box, one positioned line at a time.
            for (int i = 0; i < nlines; i++) {
                frame += "\x1b[" + std::to_string(top + i) + ";" +
                         std::to_string(left) + "H" + hlines[i];
            }
        }
        write_all(frame);
    };

    // Initial fetch (may take a moment while the model loads).
    snap = collector.collect();
    draw();

    while (!g_quit) {
        // Sleep until the next refresh, waking on input or signals.
        auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::duration<double>(interval);
        char c = 0;
        bool got_key = false;
        while (!g_quit && !got_key) {
            auto now = std::chrono::steady_clock::now();
            if (now >= deadline) break;
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            struct pollfd pfd{STDIN_FILENO, POLLIN, 0};
            int pr = poll(&pfd, 1, (int)ms);
            if (pr < 0) {
                if (errno == EINTR) {
                    if (g_winsize) { g_winsize = 0; draw(); }
                    continue;
                }
                break;
            }
            if (pr > 0) {
                ssize_t n = read(STDIN_FILENO, &c, 1);
                if (n > 0) got_key = true;
            }
        }

        if (g_quit) break;

        if (got_key) {
            switch (c) {
                case 'q': case 'Q': case 0x03: g_quit = 1; break;
                case 'r': snap = collector.collect(); draw(); continue;
                case 'p': paused = !paused; draw(); continue;
                case 'h': case '?': show_help = !show_help; draw(); continue;
                case 0x1b: // Esc closes the help overlay
                    if (show_help) { show_help = false; draw(); continue; }
                    break;
                default: break;
            }
            if (g_quit) break;
        }

        if (g_winsize) { g_winsize = 0; draw(); }

        if (!paused) {
            snap = collector.collect();
            draw();
        }
    }

    return 0;
}