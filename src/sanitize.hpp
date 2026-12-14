// Sanitiser for untrusted text (server strings, model output, tool results).
// Shared by llama-stats (render.cpp) and llama-tui (main.cpp) so both strip
// terminal control sequences identically - a hostile or buggy server must not
// be able to drive the terminal (set clipboard, change title, clear screen,
// recolour, ...) through any string it hands us.
#pragma once

#include <string>
#include <cstdint>
#include "json.hpp" // mj::utf8_decode

// Make untrusted text safe to print: no terminal control sequences, no
// layout-breaking control characters. Keeps '\n'; tabs become four spaces;
// invalid UTF-8 becomes U+FFFD. C0/C1 controls (including ESC and CR), DEL,
// bidi overrides and the unicode isolate controls are dropped.
inline std::string sanitize_text(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        uint32_t cp;
        size_t len;
        bool ok = mj::utf8_decode(s, i, cp, len);
        if (!ok) {
            out += "\xEF\xBF\xBD"; // replacement character
        } else if (cp == '\n') {
            out += '\n';
        } else if (cp == '\t') {
            out += "    ";
        } else if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp < 0xA0) ||
                   (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069)) {
            // ESC, CR, other C0/C1 controls and bidi/isolate overrides: dropped
        } else {
            out.append(s, i, len);
        }
        i += len;
    }
    return out;
}