#pragma once
#include "omniocr/core.hpp"
#include <algorithm>
#include <chrono>

namespace omniocr::native_batch {
using Clock = std::chrono::steady_clock;
struct Limits {
    uint64_t pixels=UINT64_MAX, bytes=UINT64_MAX, pending=UINT64_MAX;
    size_t items=16384;
};
struct Item {
    Json output;
    std::exception_ptr error;
};
inline bool truncated(const Json& value) {
    auto length=[](const Json& obj) {
        return obj.contains("finish_reason") && obj.at("finish_reason")=="length";
    };
    auto c=value.find("choices");
    return length(value) || (c!=value.end() && c->is_array() && !c->empty() && length(c->front()));
}
// A batch may opt into explicit indexes. Partial or ambiguous maps cannot
// safely be delivered, even if individual payloads look valid.
inline void split(std::vector<Json> raw, std::vector<Item>& out) {
    if (raw.size()!=out.size()) throw std::runtime_error("batch result count mismatch");
    const bool indexed=std::any_of(raw.begin(),raw.end(),[](const auto& r){return r.contains("index");});
    std::vector<bool> seen(indexed ? raw.size() : 0);
    for (size_t i=0;i<raw.size();++i) {
        auto& r=raw[i];
        size_t dst=i;
        if (indexed) {
            if (!r.contains("index") || !r.at("index").is_number_integer() ||
                r.at("index")<0 || r.at("index")>=raw.size())
                throw std::runtime_error("invalid batch result index");
            dst=r.at("index").get<size_t>();
            if (seen[dst]) throw std::runtime_error("duplicate batch result index");
            seen[dst]=true;
        }
        try {
            if (r.is_null()) throw std::runtime_error("null batch result");
            if (truncated(r)) throw std::runtime_error("model output truncated; raise max_tokens");
            if (r.contains("error") && !r.at("error").is_null() && r.at("error")!="" && r.at("error")!=false)
                throw std::runtime_error("batch item failed: "+r.at("error").dump().substr(0,512));
            out[dst].output=std::move(r);
        } catch (...) { out[dst].error=std::current_exception(); }
    }
}

// Fixed storage; p95 is the upper edge of the cumulative power-of-two ms bin.
struct Histogram {
    std::array<uint64_t,32> bins{};
    uint64_t count=0;
    void add(double ms) {
        size_t i=0;
        while (i+1<bins.size() && ms>double(uint64_t(1)<<i)) ++i;
        ++bins[i];
        ++count;
    }
    uint64_t p95() const {
        if (!count) return 0;
        uint64_t n=0;
        for (size_t i=0;i<bins.size();++i)
            if ((n+=bins[i])>=count-count/20) return uint64_t(1)<<i;
        return 0;
    }
};
enum class Flush { Full, Timeout, Budget };
struct Stats {
    size_t active=0, peak=0;
    uint64_t bytes=0, rejected=0, timeouts=0, cancelled=0;
    uint64_t batches=0, items=0, capacity=0, failed=0, partial=0, errors=0;
    uint64_t full=0, budget=0, timeout=0;
    Histogram queue, latency;
    void finish(size_t n,size_t bad,size_t slots,Flush cause,double ms) {
        --active;
        ++batches;
        items+=n;
        errors+=bad;
        capacity+=slots;
        failed+=bad==n;
        partial+=bad && bad<n;
        latency.add(ms);
        if (cause==Flush::Full) ++full;
        else if (cause==Flush::Budget) ++budget;
        else ++timeout;
    }
    Json metrics(bool enabled,int size,size_t queued,size_t running,const Limits& limits) const {
        return {{"enabled",enabled},{"batch_size",size},{"batches_total",batches},
            {"batch_items_total",items},{"avg_batch_size",batches?double(items)/batches:0.},
            {"fill_ratio",capacity?double(items)/capacity:0.},{"failed_batches_total",failed},
            {"partial_failed_batches_total",partial},{"failed_items_total",errors},
            {"inflight_batches",active},{"inflight_items",running},{"peak_inflight_items",peak},
            {"max_inflight_items",limits.items},{"queued_items",queued},{"queued_bytes",bytes},
            {"queue_rejected_total",rejected},{"queue_timeout_total",timeouts},{"queue_cancelled_total",cancelled},
            {"flush_full_total",full},{"flush_budget_total",budget},{"flush_timeout_total",timeout},
            {"queue_wait_ms_p95",queue.p95()},{"backend_latency_ms_p95",latency.p95()}};
    }
};
}
