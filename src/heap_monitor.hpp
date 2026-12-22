#pragma once
#include "allocator.hpp"
#include "image_cache.hpp"
#include "cgroup_memory.hpp"
#include <atomic>

namespace omniocr {
inline Json heap_metrics(const heap::Stats& s) {
    Json out={{"name",heap::name},{"stats_available",s.available},
              {"background_thread",s.background},{"arenas",s.arenas},
              {"dirty_decay_ms",s.dirty_ms},{"muzzy_decay_ms",s.muzzy_ms},
              {"purges_total",s.purges},{"control_errors_total",s.errors}};
    if (s.available) {
        out.update(Json{{"allocated_bytes",s.allocated},{"active_bytes",s.active},
            {"resident_bytes",s.resident},{"mapped_bytes",s.mapped},{"retained_bytes",s.retained},
            {"dirty_bytes",s.dirty},{"muzzy_bytes",s.muzzy},
            {"fragmentation_ratio",s.allocated ? Json(double(s.active)/s.allocated) : Json(nullptr)}});
    }
    return out;
}
inline std::atomic<bool> heap_pressure{false};

// Sample off the HTTP path; mallctl epoch refresh and purge never run under
// the server scheduler lock. This controller does not adjust inference AIMD.
class HeapMonitor {
    using Clock=std::chrono::steady_clock;
    const double high_,recover_,critical_;
    const bool dynamic_;
    bool pressure_=false;
    Clock::time_point next_{};
    const heap::Stats normal_=heap::snapshot();
    std::mutex mutex_;
    Json latest_=heap_metrics(normal_);
public:
    explicit HeapMonitor(const Json& j)
        : high_(j.value("high_ratio",.80)),recover_(j.value("recover_ratio",.70)),
          critical_(j.value("critical_ratio",.90)),dynamic_(j.value("dynamic_reclaim",true)) {
        if (!(0<recover_ && recover_<high_ && high_<critical_ && critical_<=1))
            throw std::runtime_error("invalid allocator watermarks");
        image_cache().configure(j.value("image_cache_bytes",uint64_t(64)<<20));
    }
    void sample(CgroupMemory::Sample memory, Clock::time_point now=Clock::now()) {
        const auto [used,limit]=memory;
        const bool measured=used && limit && *limit;
        const double ratio=measured ? double(*used)/ *limit : 0;
        const bool pressure=dynamic_ && measured && (ratio>=high_ || (pressure_ && ratio>recover_));
        heap_pressure.store(pressure);
        image_cache().maintain(pressure);
        if (pressure!=pressure_) {
            heap::decay(pressure ? std::min<int64_t>(250,normal_.dirty_ms<0?250:normal_.dirty_ms)
                                 : normal_.dirty_ms, pressure ? 0 : normal_.muzzy_ms);
            pressure_=pressure;
        }
        if (pressure && ratio>=critical_ && now>=next_) {
            heap::purge();
            next_=now+std::chrono::seconds(5);
        }
        auto value=heap_metrics(heap::snapshot());
        value["pressure"]=pressure;
        value["dynamic_reclaim"]=dynamic_;
        value["cgroup_ratio"]=measured ? Json(ratio) : Json(nullptr);
        std::lock_guard<std::mutex> lock(mutex_);
        latest_=std::move(value);
    }
    Json metrics() {
        std::lock_guard<std::mutex> lock(mutex_);
        auto out=latest_;
        out["image_cache"]=image_cache().metrics();
        return out;
    }
};
}
