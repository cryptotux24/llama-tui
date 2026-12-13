// Minimal Prometheus exposition format parser (the text served by
// llama-server's GET /metrics). Header-only.
#pragma once

#include <string>
#include <vector>
#include <map>

struct PromSample {
    std::string name;                        // e.g. "llamacpp:prompt_tokens_total"
    std::map<std::string, std::string> labels; // may be empty
    double value = 0.0;
};

// Parse exposition text into samples. Comment lines ("# ...") are skipped;
// malformed lines are ignored. Never throws.
std::vector<PromSample> prom_parse(const std::string& text);

// Convenience: value of the first sample with the given metric name
// (has_value=false when absent).
inline bool prom_get(const std::vector<PromSample>& samples,
                     const std::string& name, double& out) {
    for (const auto& s : samples) {
        if (s.name == name) { out = s.value; return true; }
    }
    return false;
}