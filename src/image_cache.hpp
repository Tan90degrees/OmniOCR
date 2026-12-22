#pragma once
#include "omniocr/core.hpp"
#include <chrono>
#include <list>
#include <mutex>

namespace omniocr {
// Cache only fully overwritten RGB storage. Exact capacity keeps the page
// and BOX lease equal to the true capacity; never round up to a larger bin.
class ImageCache {
    using Clock=std::chrono::steady_clock;
    struct Entry { std::vector<uint8_t> rgb; Clock::time_point since; };
    std::mutex mutex_;
    std::list<Entry> idle_;
    uint64_t limit_=0, bytes_=0, peak_=0, hits_=0, misses_=0, evictions_=0;
    bool pressure_=false;
    static constexpr size_t minimum=256*1024;
    void evict() {
        bytes_-=idle_.front().rgb.capacity();
        idle_.pop_front();
        ++evictions_;
    }
public:
    void configure(uint64_t limit) {
        std::lock_guard<std::mutex> lock(mutex_);
        limit_=limit;
        while (bytes_>limit_) evict();
    }
    void maintain(bool pressure) {
        std::lock_guard<std::mutex> lock(mutex_);
        pressure_=pressure;
        const auto cutoff=Clock::now()-std::chrono::seconds(10);
        while (!idle_.empty() && (pressure || idle_.front().since<=cutoff)) evict();
    }
    std::vector<uint8_t> take(size_t n) {
        if (n>=minimum) {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto it=idle_.begin();it!=idle_.end();++it) {
                if (it->rgb.size()!=n) continue;
                auto buffer=std::move(it->rgb);
                idle_.erase(it);
                bytes_-=n;
                ++hits_;
                return buffer;
            }
            ++misses_;
        }
        return std::vector<uint8_t>(n);
    }
    void recycle(std::vector<uint8_t>&& rgb) noexcept {
        if (rgb.size()<minimum || rgb.capacity()!=rgb.size()) return;
        try {
            std::lock_guard<std::mutex> lock(mutex_);
            const auto n=rgb.size();
            if (pressure_ || n>limit_) return;
            while (bytes_>limit_-n || idle_.size()>=128) evict();
            idle_.push_back({std::move(rgb),Clock::now()});
            bytes_+=n;
            peak_=std::max(peak_,bytes_);
        } catch (...) { /* allocation failure: let the owner free its image */ }
    }
    Json metrics() {
        std::lock_guard<std::mutex> lock(mutex_);
        return {{"limit_bytes",limit_},{"cached_bytes",bytes_},{"peak_bytes",peak_},
                {"buffers",idle_.size()},{"hits",hits_},{"misses",misses_},
                {"evictions",evictions_},{"bypassed",pressure_}};
    }
};
inline ImageCache& image_cache() { static ImageCache instance; return instance; }
}
