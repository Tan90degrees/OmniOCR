#pragma once
#include "omniocr/core.hpp"
#include <algorithm>
#include <chrono>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace omniocr {
// Read cumulative CPU seconds, including PDFium and converter children.
inline double cpu_seconds(const fs::path& dir) {
    std::ifstream input(dir / "cpu.stat");
    std::string key;
    double value;
    while (input >> key >> value)
        if (key == "usage_usec") return value / 1000000.;
    return -1;
}

class ResourceGate {
    size_t maximum_, minimum_, active_=0, limit_;
    double high_, recover_, stop_, cpu_, utilization_=0;
    int interval_;
    bool pressure_=false, critical_=false, busy_=false, waiting_=false;
    uint64_t rejected_=0, stopped_=0, overloads_=0;
    std::optional<uint64_t> used_, capacity_;
public:
    ResourceGate(const Json& j, size_t hard)
        : maximum_(j.value("max_concurrency",hard)), minimum_(j.value("min_concurrency",size_t(1))),
          limit_(maximum_), high_(j.value("memory_high_ratio",.85)),
          recover_(j.value("memory_recover_ratio",.75)), stop_(j.value("memory_stop_ratio",.95)),
          cpu_(j.value("cpu_cores",0)), interval_(j.value("sample_interval_ms",500)) {
        if (!minimum_ || minimum_>maximum_ || maximum_>hard ||
            !(recover_>0 && recover_<high_ && high_<stop_ && stop_<=1))
            throw std::runtime_error("invalid resource admission bounds");
    }
    void sample(std::optional<uint64_t> used, std::optional<uint64_t> capacity,
                uint64_t overloads=0, bool waiting=false, double cores=-1) {
        used_=used; capacity_=capacity;
        if (used && capacity && *capacity) {
            const double ratio=double(*used)/ *capacity;
            pressure_=ratio>=high_ || (pressure_ && ratio>recover_);
            critical_=ratio>=stop_ || (critical_ && ratio>high_);
        }
        if (cpu_ && cores>=0) {
            utilization_=cores/cpu_;
            busy_=utilization_>=.95 || (busy_ && utilization_>.85);
        }
        waiting_=waiting || overloads>overloads_;
        overloads_=overloads;
        // No throughput feedback or ramp: return all slots as soon as resources recover.
        limit_=pressure_ ? minimum_ : busy_ || waiting_ ?
            std::clamp(active_,minimum_,maximum_) : maximum_;
    }
    bool constrained() const { return pressure_ || busy_ || waiting_; }
    bool critical() const { return critical_; }
    size_t limit() const { return limit_; }
    int sample_interval_ms() const { return interval_; }
    void active(size_t n) { active_=n; }
    void rejection(bool critical) { ++(critical ? stopped_ : rejected_); }
    Json metrics() const {
        return {{"enabled",true},{"limit",limit_},{"inflight",active_},{"critical",critical_},
            {"memory_pressure",pressure_},{"cpu_pressure",busy_},{"cpu_ratio",utilization_},
            {"global_budget_waiting",waiting_},{"global_budget_overloads_total",overloads_},
            {"rejected_total",rejected_},{"critical_rejected_total",stopped_},
            {"cgroup_memory_available",bool(used_ && capacity_)},
            {"cgroup_memory_used_bytes",used_?Json(*used_):Json(nullptr)},
            {"cgroup_memory_limit_bytes",capacity_?Json(*capacity_):Json(nullptr)}};
    }
};
}
