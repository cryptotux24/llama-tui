// Full-screen TUI: alternate screen, raw mode, poll()-based loop.
// Keys: q/Ctrl-C quit, r refresh, p pause, h/? help.
#pragma once

#include <string>

int run_tui(class Collector& collector, const std::string& url,
            double interval, bool color);