#include "stats.hpp"

#include <ctime>
#include <cstdio>
#include <cmath>
#include <algorithm>
#include <set>

static double monotonic_now() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

Collector::Collector(std::string url, std::string api_key, long timeout_sec, double window_sec)
    : url_(std::move(url)), api_key_(std::move(api_key)), timeout_(timeout_sec), window_(window_sec) {
    // Normalize: strip trailing slash.
    while (url_.size() > 1 && url_.back() == '/') url_.pop_back();
    start_ = monotonic_now(); // tool uptime baseline
}

HttpResult Collector::get(const std::string& path) {
    HttpHeaderList hdrs;
    if (!api_key_.empty()) hdrs.push_back({"Authorization", "Bearer " + api_key_});
    // Status endpoints return small JSON; cap the body so a hostile server
    // cannot make us buffer (and then parse/amplify) hundreds of MB.
    return http_request(url_ + path, "GET", "", hdrs, timeout_, nullptr, kHttpJsonBodyCap);
}

void Collector::note_history(double now, long total_decoded) {
    history_.push_back({now, total_decoded});
    // Keep the window plus one sample for the rate calculation.
    while (history_.size() > 2 && now - history_.front().first > window_) {
        history_.pop_front();
    }
    for (auto& kv : slot_history_) {
        auto& q = kv.second;
        while (q.size() > 2 && now - q.front().t > window_) q.pop_front();
    }
}

// Parse JSON, returning a null Value and setting err on failure.
static mj::Value parse_json(const std::string& body, std::string& err) {
    try {
        return mj::parse(body);
    } catch (const mj::ParseError& e) {
        err = e.what();
        return mj::Value();
    }
}

static std::string status_err(const HttpResult& r) {
    if (!r.error.empty()) return r.error;
    return "HTTP " + std::to_string(r.status);
}

Snapshot Collector::collect() {
    Snapshot s;
    double now = monotonic_now();

    // --- /health -------------------------------------------------------
    HttpResult h = get("/health");
    if (h.ok()) {
        s.reachable = true;
        s.health_status = h.status;
        s.healthy = true;
    } else if (h.status == 503) {
        s.reachable = true;
        s.health_status = 503;
        s.loading = true;
    } else if (h.status != 0) {
        s.reachable = true;
        s.health_status = h.status;
        s.error = status_err(h);
    } else {
        s.error = h.error;
    }

    // --- uptime ----------------------------------------------------------
    // Exact: seconds since this process started. No estimates.
    s.tool_uptime = now - start_;

    // --- /props (fetched once, then cached - it rarely changes) ----------
    if (!props_cached_) {
        HttpResult p = get("/props");
        if (p.ok()) {
            std::string err;
            mj::Value v = parse_json(p.body, err);
            if (!err.empty()) {
                s.props_error = "bad JSON: " + err;
            } else {
                s.raw_props = std::move(v); // move, don't copy (the body can be MBs)
                s.has_props = true;
                if (const mj::Value* mp = s.raw_props.find("model_path")) s.model_path = mp->as_string();
                if (const mj::Value* bi = s.raw_props.find("build_info")) s.build_info = bi->as_string();
                if (const mj::Value* sl = s.raw_props.find("is_sleeping")) s.is_sleeping = sl->as_bool();
                if (const mj::Value* ts = s.raw_props.find("total_slots")) s.total_slots = mj::clamp_l(ts->as_number());
                if (const mj::Value* dgs = s.raw_props.find("default_generation_settings")) {
                    if (const mj::Value* nc = dgs->find("n_ctx")) s.n_ctx = mj::clamp_l(nc->as_number());
                }
                // Cache for later polls (a failed fetch stays uncached).
                cached_props_ = s.raw_props;
                cached_model_path_ = s.model_path;
                cached_build_info_ = s.build_info;
                cached_is_sleeping_ = s.is_sleeping;
                cached_total_slots_ = s.total_slots;
                cached_n_ctx_ = s.n_ctx;
                props_cached_ = true;
            }
        } else {
            s.props_error = status_err(p);
            if (p.status == 401 || p.status == 403) s.props_error += " (unauthorized - set --api-key?)";
        }
    } else {
        s.raw_props = cached_props_;
        s.has_props = true;
        s.model_path = cached_model_path_;
        s.build_info = cached_build_info_;
        s.is_sleeping = cached_is_sleeping_;
        s.total_slots = cached_total_slots_;
        s.n_ctx = cached_n_ctx_;
    }

    // --- /slots ---------------------------------------------------------
    HttpResult sl = get("/slots");
    long total_decoded = 0;
    if (sl.ok()) {
        std::string err;
        mj::Value v = parse_json(sl.body, err);
        if (!err.empty()) {
            s.slots_error = "bad JSON: " + err;
        } else if (!v.is_array()) {
            s.slots_error = "unexpected response (not a JSON array)";
        } else {
            s.raw_slots = v;
            s.has_slots = true;
            std::set<long> seen_ids; // slot ids present in this response (for pruning)
            for (const mj::Value& item : s.raw_slots.arr) {
                SlotInfo si;
                if (const mj::Value* x = item.find("id")) si.id = mj::clamp_l(x->as_number());
                if (const mj::Value* x = item.find("id_task")) si.id_task = mj::clamp_l(x->as_number());
                if (const mj::Value* x = item.find("n_ctx")) si.n_ctx = mj::clamp_l(x->as_number());
                if (const mj::Value* x = item.find("is_processing")) si.is_processing = x->as_bool();
                if (const mj::Value* x = item.find("n_prompt_tokens")) {
                    si.n_prompt_tokens = mj::clamp_l(x->as_number());
                }
                // next_token: an object on older servers, an array on newer
                // ones (one entry per output sequence). Sum n_decoded over
                // all entries; take n_remain from the first entry that has one.
                if (const mj::Value* nt = item.find("next_token")) {
                    auto parse_nt = [&](const mj::Value& v) {
                        if (const mj::Value* x = v.find("n_decoded")) si.n_decoded += mj::clamp_l(x->as_number());
                        if (si.n_remain < 0) {
                            if (const mj::Value* x = v.find("n_remain")) si.n_remain = mj::clamp_l(x->as_number());
                        }
                    };
                    if (nt->is_array()) {
                        for (const mj::Value& e : nt->arr) parse_nt(e);
                    } else {
                        parse_nt(*nt);
                    }
                }
                if (const mj::Value* params = item.find("params")) {
                    if (const mj::Value* x = params->find("temperature")) si.temperature = x->as_number();
                }
                total_decoded += si.n_decoded;
                seen_ids.insert(si.id);
                auto& q = slot_history_[si.id];
                q.push_back({now, si.n_decoded, si.is_processing});
                // Per-slot live rate: only meaningful while the slot is
                // generating. Baseline = oldest sample in the window that was
                // still processing, so idle time before/inside the window
                // does not dilute the rate, and idle slots report nothing.
                if (si.is_processing && q.size() >= 2) {
                    int base_i = -1;
                    for (size_t i = 0; i < q.size(); i++) {
                        if (q[i].processing) { base_i = (int)i; break; }
                    }
                    if (base_i >= 0) {
                        double dt = q.back().t - q[base_i].t;
                        if (dt > 0.05 && q.back().decoded >= q[base_i].decoded) {
                            si.live_tps = (double)(q.back().decoded - q[base_i].decoded) / dt;
                        }
                    }
                }
                s.slots.push_back(si);
            }
            // Drop the history of slot ids that the latest response no longer
            // reports. Without this, a server that rotates slot ids would grow
            // slot_history_ on every poll (unbounded memory).
            for (auto it = slot_history_.begin(); it != slot_history_.end();) {
                if (seen_ids.count(it->first)) ++it;
                else it = slot_history_.erase(it);
            }
        }
    } else {
        s.slots_error = status_err(sl);
        if (sl.status == 401 || sl.status == 403) s.slots_error += " (unauthorized - set --api-key?)";
    }
    note_history(now, total_decoded);

    // --- live rate over the sliding window ------------------------------
    // Preferred: sum of the per-slot rates of busy slots (works without
    // --metrics, straight from /slots). Fallback: cumulative decoded delta
    // when /slots is unavailable.
    double live_sum = 0.0;
    bool any_busy = false;
    for (const SlotInfo& si : s.slots) {
        if (si.is_processing && si.live_tps > 0.0) { live_sum += si.live_tps; any_busy = true; }
    }
    if (any_busy) {
        s.live_tps = live_sum;
        s.has_live = true;
    } else if (history_.size() >= 2) {
        double dt = history_.back().first - history_.front().first;
        if (dt > 0.05) {
            s.live_tps = (double)(history_.back().second - history_.front().second) / dt;
            s.has_live = s.live_tps > 0.0;
        }
    }
    // --- /metrics (optional; needs server --metrics) ---------------------
    HttpResult m = get("/metrics");
    if (m.ok()) {
        s.metrics = prom_parse(m.body);
        s.has_metrics = !s.metrics.empty();
        if (!s.has_metrics) s.metrics_error = "no metrics in response";
        double v;
        auto getm = [&](const char* name, double& dst) {
            if (prom_get(s.metrics, name, v)) dst = v;
        };
        getm("llamacpp:prompt_tokens_total", s.prompt_tokens_total);
        getm("llamacpp:prompt_seconds_total", s.prompt_seconds_total);
        getm("llamacpp:tokens_predicted_total", s.tokens_predicted_total);
        getm("llamacpp:tokens_predicted_seconds_total", s.tokens_predicted_seconds_total);
        getm("llamacpp:requests_processing", s.requests_processing);
        getm("llamacpp:requests_deferred", s.requests_deferred);
        getm("llamacpp:n_tokens_max", s.n_tokens_max);
        getm("llamacpp:n_decode_total", s.n_decode_total);
        getm("llamacpp:n_busy_slots_per_decode", s.n_busy_slots_per_decode);
        getm("llamacpp:spec_decode_num_draft_tokens_total", s.spec_draft_total);
        getm("llamacpp:spec_decode_num_accepted_tokens_total", s.spec_accepted_total);
        getm("llamacpp:spec_decode_num_drafts_total", s.spec_drafts_total);

        if (s.tokens_predicted_seconds_total > 0.0) {
            s.gen_tps_avg = s.tokens_predicted_total / s.tokens_predicted_seconds_total;
        }
        if (s.prompt_seconds_total > 0.0) {
            s.prompt_tps_avg = s.prompt_tokens_total / s.prompt_seconds_total;
        }
        if (s.spec_draft_total > 0.0) {
            s.spec_accept_ratio = s.spec_accepted_total / s.spec_draft_total;
        }
    } else if (m.status == 404 || m.status == 400 || m.status == 403) {
        s.metrics_error = "server started without --metrics";
    } else {
        s.metrics_error = status_err(m);
    }

    // --- /lora-adapters (optional; fetched once, then cached) ------------
    if (!lora_cached_) {
        HttpResult l = get("/lora-adapters");
        if (l.ok()) {
            std::string err;
            mj::Value v = parse_json(l.body, err);
            if (err.empty() && v.is_array()) {
                s.has_lora = true;
                s.lora_count = (long)v.arr.size();
                cached_lora_count_ = s.lora_count;
                lora_cached_ = true;
            }
        }
    } else {
        s.has_lora = true;
        s.lora_count = cached_lora_count_;
    }

    return s;
}

// ---------------------------------------------------------------- json

mj::Value Snapshot::to_json(const std::string& server) const {
    mj::Value root = mj::Value::mkObj();
    root["server"] = mj::Value::mkStr(server);
    root["time"] = mj::Value::mkNum((double)time(nullptr));

    mj::Value health = mj::Value::mkObj();
    health["reachable"] = mj::Value::mkBool(reachable);
    health["status"] = mj::Value::mkNum((double)health_status);
    health["ok"] = mj::Value::mkBool(healthy);
    health["loading"] = mj::Value::mkBool(loading);
    if (!error.empty()) health["error"] = mj::Value::mkStr(error);
    root["health"] = health;

    root["props"] = has_props ? raw_props : mj::Value();
    root["slots"] = has_slots ? raw_slots : mj::Value();

    // Build the metrics object without Value::operator[]: that searches the
    // key list linearly, which makes the whole object quadratic in the number
    // of distinct metric names. An index map gives O(log n) lookup while the
    // entry vector keeps the original sample order (last sample per name wins,
    // exactly as the operator[] version did).
    std::vector<std::pair<std::string, mj::Value>> entries;
    std::map<std::string, size_t> index;
    for (const PromSample& smp : metrics) {
        mj::Value v = mj::Value::mkNum(smp.value);
        if (!smp.labels.empty()) {
            mj::Value labels = mj::Value::mkObj();
            for (const auto& kv : smp.labels) {
                labels[kv.first] = mj::Value::mkStr(kv.second);
            }
            v["labels"] = labels;
        }
        auto it = index.find(smp.name);
        if (it != index.end()) {
            entries[it->second].second = std::move(v);
        } else {
            index[smp.name] = entries.size();
            entries.emplace_back(smp.name, std::move(v));
        }
    }
    mj::Value metrics_json = mj::Value::mkObj();
    metrics_json.obj = std::move(entries);
    root["metrics"] = metrics_json;

    mj::Value derived = mj::Value::mkObj();
    derived["gen_tps_avg"] = mj::Value::mkNum(gen_tps_avg);
    derived["prompt_tps_avg"] = mj::Value::mkNum(prompt_tps_avg);
    derived["has_live"] = mj::Value::mkBool(has_live);
    derived["live_tps"] = mj::Value::mkNum(live_tps);
    derived["spec_accept_ratio"] = mj::Value::mkNum(spec_accept_ratio);
    root["derived"] = derived;

    mj::Value uptime = mj::Value::mkObj();
    uptime["tool_sec"] = mj::Value::mkNum(tool_uptime);
    root["uptime"] = uptime;

    if (has_lora) {
        mj::Value lora = mj::Value::mkObj();
        lora["count"] = mj::Value::mkNum((double)lora_count);
        root["lora"] = lora;
    }
    return root;
}

// ---------------------------------------------------------------- helpers

std::string fmt_num(double v) {
    bool neg = v < 0;
    double a = std::fabs(v);
    // Clamp before casting: a server-supplied counter of e.g. 1e30 (or NaN/inf)
    // would otherwise be undefined behaviour when converted to long long.
    long long ip = mj::clamp_ll(a);
    std::string intpart = std::to_string(ip);
    std::string out;
    int count = 0;
    for (int i = (int)intpart.size() - 1; i >= 0; i--) {
        out += intpart[i];
        if (++count % 3 == 0 && i > 0) out += ',';
    }
    std::reverse(out.begin(), out.end());
    return (neg ? "-" : "") + out;
}

std::string fmt_tok_s(double v) {
    if (v <= 0.0) return "-";
    char buf[32];
    snprintf(buf, sizeof(buf), "%.1f tok/s", v);
    return buf;
}

// Human duration: "42s", "5m 32s", "3h 12m", "2d 5h"; negative -> "-".
std::string fmt_duration(double sec) {
    if (sec < 0.0) return "-";
    long long s = (long long)sec;
    if (s < 60) return std::to_string(s) + "s";
    long long m = s / 60;
    if (m < 60) return std::to_string(m) + "m " + std::to_string(s % 60) + "s";
    long long h = m / 60;
    if (h < 24) return std::to_string(h) + "h " + std::to_string(m % 60) + "m";
    return std::to_string(h / 24) + "d " + std::to_string(h % 24) + "h";
}