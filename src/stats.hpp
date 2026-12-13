// Collector: polls the llama.cpp server's status endpoints and merges them
// into one Snapshot. Read-only - this tool never mutates server state.
//
// Endpoints used:
//   GET /health         - readiness (200 ok / 503 loading)
//   GET /props          - model path, build info, slot count, n_ctx, sleeping
//                         (fetched once, then cached - it rarely changes)
//   GET /slots          - per-slot processing state (decoded/remaining tokens)
//   GET /metrics        - Prometheus counters (only with server --metrics)
//   GET /lora-adapters  - loaded LoRA adapters (optional; fetched once, cached)
#pragma once

#include <string>
#include <vector>
#include <deque>
#include <map>
#include "json.hpp"
#include "http.hpp"
#include "prom.hpp"

struct SlotInfo {
    long id = 0;
    long id_task = -1;
    long n_ctx = 0;
    bool is_processing = false;
    long n_decoded = 0;
    long n_remain = -1;
    long n_prompt_tokens = 0; // prompt tokens in the slot's context (newer servers)
    double temperature = 0.0;
    double live_tps = 0.0; // per-slot rate over the history window
};

struct Snapshot {
    // Connection / health
    bool reachable = false;
    long health_status = 0;
    bool healthy = false;   // /health returned 200
    bool loading = false;   // /health returned 503
    std::string error;      // transport error of the most recent probe

    // /props
    bool has_props = false;
    std::string props_error;    // why /props failed (for diagnostics)
    std::string model_path;
    std::string build_info;
    bool is_sleeping = false;
    long total_slots = 0;
    long n_ctx = 0;
    mj::Value raw_props = mj::Value::mkObj();

    // /slots
    bool has_slots = false;
    std::string slots_error;    // why /slots failed (for diagnostics)
    std::vector<SlotInfo> slots;
    mj::Value raw_slots = mj::Value::mkArr();

    // /metrics (absent when the server runs without --metrics)
    bool has_metrics = false;
    std::string metrics_error;  // e.g. "server started without --metrics"
    std::vector<PromSample> metrics;
    double prompt_tokens_total = 0.0;
    double prompt_seconds_total = 0.0;
    double tokens_predicted_total = 0.0;
    double tokens_predicted_seconds_total = 0.0;
    double requests_processing = 0.0;
    double requests_deferred = 0.0;
    double n_tokens_max = 0.0;
    double n_decode_total = 0.0;
    double n_busy_slots_per_decode = 0.0;
    double spec_draft_total = 0.0;
    double spec_accepted_total = 0.0;
    double spec_drafts_total = 0.0;

    // /lora-adapters (optional)
    bool has_lora = false;
    long lora_count = 0;

    // Derived
    double gen_tps_avg = 0.0;    // cumulative generation throughput
    double prompt_tps_avg = 0.0; // cumulative prompt throughput
    double spec_accept_ratio = -1.0; // accepted/draft, -1 when n/a
    double live_tps = 0.0;       // generation rate over the sliding window
    bool has_live = false;       // at least two samples in the window

    // Uptime. If the server reports its own uptime (e.g. in /props), that
    // value is used; otherwise the tool uptime (exact, seconds since this
    // process started) is shown. No estimates.
    double tool_uptime = 0.0;    // seconds since llama-stats started
    double server_uptime = -1.0; // server-reported uptime, -1 when not provided

    // Machine-readable merge of everything (for --json)
    mj::Value to_json(const std::string& server) const;
};

class Collector {
public:
    Collector(std::string url, std::string api_key, long timeout_sec, double window_sec);

    // Poll the dynamic endpoints (/health, /slots, /metrics) plus the
    // cached-once static ones (/props, /lora-adapters); update the live-rate
    // history and return the snapshot.
    Snapshot collect();

    const std::string& url() const { return url_; }

private:
    HttpResult get(const std::string& path);
    void note_history(double now, long total_decoded);

    std::string url_;
    std::string api_key_;
    long timeout_;
    double window_;
    // Monotonic second of process start (tool uptime baseline).
    double start_ = 0.0;
    // (monotonic seconds, cumulative decoded tokens across all slots)
    std::deque<std::pair<double, long>> history_;
    // Per-slot history, keyed by slot id. The processing flag lets the rate
    // calculation ignore idle stretches, so a slot that just started
    // generating does not report a rate diluted by idle time.
    struct HistSample { double t; long decoded; bool processing; };
    std::map<long, std::deque<HistSample>> slot_history_;

    // /props and /lora-adapters rarely change: fetch them once (first
    // success) and reuse the cached values on later polls. A failed fetch
    // is not cached, so a server that was not up yet is picked up later.
    bool props_cached_ = false;
    mj::Value cached_props_;
    std::string cached_model_path_;
    std::string cached_build_info_;
    bool cached_is_sleeping_ = false;
    long cached_total_slots_ = 0;
    long cached_n_ctx_ = 0;
    bool lora_cached_ = false;
    long cached_lora_count_ = 0;
};

// Format helpers shared by the plain-text and TUI renderers.
std::string fmt_num(double v);   // 12345 -> "12,345"
std::string fmt_tok_s(double v); // "42.3 tok/s" or "-"
std::string fmt_duration(double sec); // 3725 -> "1h 2m", -1 -> "-"