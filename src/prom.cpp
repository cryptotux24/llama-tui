#include "prom.hpp"

#include <cstdlib>
#include <cstring>

namespace {

    std::string trim(const std::string& s) {
        size_t a = s.find_first_not_of(" \t\r\n");
        size_t b = s.find_last_not_of(" \t\r\n");
        return a == std::string::npos ? "" : s.substr(a, b - a + 1);
    }

    // Parse the label list "{a=\"1\",b=\"2\"}" starting at i (points at '{').
    // Advances i past '}'. Returns false on malformed input.
    bool parse_labels(const std::string& s, size_t& i, std::map<std::string, std::string>& out) {
        if (i >= s.size() || s[i] != '{') return true; // no labels
        i++;
        while (i < s.size() && s[i] != '}') {
            size_t eq = s.find('=', i);
            if (eq == std::string::npos) return false;
            std::string key = trim(s.substr(i, eq - i));
            i = eq + 1;
            if (i >= s.size() || s[i] != '"') return false;
            i++;
            std::string val;
            while (i < s.size() && s[i] != '"') {
                if (s[i] == '\\' && i + 1 < s.size()) { val += s[i + 1]; i += 2; }
                else val += s[i++];
            }
            if (i >= s.size()) return false;
            i++; // closing quote
            out[key] = val;
            // skip to next ',' or '}'
            while (i < s.size() && s[i] != ',' && s[i] != '}') i++;
        }
        if (i < s.size()) i++; // '}'
        return true;
    }

} // namespace

std::vector<PromSample> prom_parse(const std::string& text) {
    std::vector<PromSample> out;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t nl = text.find('\n', pos);
        std::string line = nl == std::string::npos ? text.substr(pos) : text.substr(pos, nl - pos);
        pos = nl == std::string::npos ? text.size() : nl + 1;
        if (line.empty() || line[0] == '#') continue;

        // Metric name up to '{', ' ' or end.
        size_t i = 0;
        while (i < line.size() && line[i] != '{' && line[i] != ' ') i++;
        if (i == 0) continue;
        PromSample s;
        s.name = line.substr(0, i);
        if (i < line.size() && line[i] == '{') {
            if (!parse_labels(line, i, s.labels)) continue;
        }
        // Skip whitespace, parse value (first token; ignore timestamp).
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) i++;
        const char* start = line.c_str() + i;
        char* end = nullptr;
        double v = strtod(start, &end);
        if (end == start) continue;
        s.value = v;
        out.push_back(std::move(s));
    }
    return out;
}