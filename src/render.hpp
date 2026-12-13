// Frame renderer shared by the TUI and the plain-text one-shot mode.
// build_frame() returns the full screen as a string; with color=false it
// contains no ANSI escapes, so the same layout works through a pipe.
#pragma once

#include <string>
#include "stats.hpp"

struct RenderOpts {
    std::string url;
    double interval = 1.0;
    bool paused = false;
    bool color = true;
    int width = 80;
    int height = 24;
    bool show_footer = true; // key hints - TUI only
    // TUI only: position every line with explicit cursor addressing
    // (\x1b[row;1H) instead of relying on LF semantics, which differ
    // between terminals (some keep the column on LF, which shreds
    // partial-width lines like the help box into a diagonal cascade).
    bool position = false;
};

std::string build_frame(const Snapshot& s, const RenderOpts& o);

// Help overlay for the TUI (no ANSI when color is off). Returns a bordered
// box; help_box_width() gives its width so the TUI can center it.
std::string build_help(const RenderOpts& o);
int help_box_width(int term_width);