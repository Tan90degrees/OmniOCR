#pragma once
#include "omniocr/core.hpp"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <set>

namespace omniocr {
namespace memory {
constexpr uint64_t MiB = 1ULL << 20;
enum Stage { input, page, box, result, finalize, stages };
inline constexpr const char* names[] = {"input", "page", "box", "result", "finalize"};
inline uint64_t add(uint64_t a, uint64_t b) {
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}
inline uint64_t mul(uint64_t a, uint64_t b) {
    return b && a > UINT64_MAX / b ? UINT64_MAX : a * b;
}
struct LimitError final : std::runtime_error { using std::runtime_error::runtime_error; };
struct Usage {
    std::multiset<uint64_t> deferred;
    uint64_t executing=0;
    uint64_t headroom() const { return deferred.empty()?0:*deferred.rbegin(); }
    uint64_t bytes = 0, peak = 0, largest_request = 0;
    uint64_t leases = 0, waiting = 0, waited = 0, rejected = 0;
};
struct File {
    std::array<Usage, stages> usage;
    uint64_t source_bytes = 0, expanded_bytes = 0;
    int pages_total = 0;
    uint64_t bytes = 0, peak = 0;
};
class Budget;
} // namespace memory

class MemoryLease {
    friend class memory::Budget;
    memory::Budget* owner_ = nullptr;
    std::shared_ptr<memory::File> file_;
    memory::Stage stage_ = memory::input;
    uint64_t bytes_ = 0, deferred_ = 0, executing_ = 0;
    MemoryLease(memory::Budget* owner, const std::shared_ptr<memory::File>& file,
                memory::Stage stage, uint64_t bytes)
        : owner_(owner), file_(file), stage_(stage), bytes_(bytes) {}
public:
    MemoryLease() = default;
    MemoryLease(const MemoryLease&) = delete;
    MemoryLease& operator=(const MemoryLease&) = delete;
    MemoryLease(MemoryLease&& other) noexcept { *this = std::move(other); }
    MemoryLease& operator=(MemoryLease&& other) noexcept;
    ~MemoryLease();
    explicit operator bool() const { return owner_ != nullptr; }
    MemoryLease reserve(memory::Stage stage, uint64_t bytes) const;
    void require_at_least(uint64_t bytes) const;
    uint64_t bytes() const { return bytes_; }
    void shrink(uint64_t bytes);
    void retain(uint64_t extra);
    MemoryLease reserve_crop(uint64_t resident,uint64_t workspace) const;
    void begin_execution();
};

namespace memory {
class Budget {
    friend class omniocr::MemoryLease;
    const int timeout_ms_;
    const uint64_t pages_per_file_, boxes_per_file_, result_per_file_;
    const std::array<uint64_t, stages> limits_;
    const uint64_t page_per_file_, box_per_file_;
    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::array<Usage, stages> usage_{};
    uint64_t used_ = 0, peak_ = 0, global_overloads_ = 0, global_waiters_ = 0;

    static Json status(const Usage& u) {
        return {{"execution_bytes",u.executing},{"deferred_count",u.deferred.size()},
                {"workspace_headroom_bytes",u.headroom()},{"bytes", u.bytes}, {"peak_bytes", u.peak}, {"leases", u.leases},
                {"largest_request_bytes", u.largest_request}, {"waiting", u.waiting}, {"waited_total", u.waited}, {"rejected_total", u.rejected}};
    }
    void observe(File& file, Stage stage, uint64_t bytes) {
        auto& u = usage_[stage].largest_request;
        auto& f = file.usage[stage].largest_request;
        u = std::max(u, bytes);
        f = std::max(f, bytes);
    }
    uint64_t file_limit(Stage stage) const {
        if (stage == page) return page_per_file_;
        if (stage == box) return box_per_file_;
        if (stage == result) return std::min(result_per_file_, limits_[stage]);
        return limits_[stage];
    }
    void charge(File& file, Stage stage, uint64_t bytes) {
        for (auto* u : {&usage_[stage], &file.usage[stage]}) {
            u->bytes += bytes;
            u->peak = std::max(u->peak, u->bytes);
        }
        used_ += bytes;
        file.bytes += bytes;
        peak_ = std::max(peak_, used_);
        file.peak = std::max(file.peak, file.bytes);
    }
    [[noreturn]] void reject(File& f, Stage stage, const char* detail) {
        ++usage_[stage].rejected;
        ++f.usage[stage].rejected;
        throw LimitError(std::string("memory budget ") + names[stage] + ": " + detail);
    }
    void release(MemoryLease& lease, uint64_t remaining, bool close) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto delta = lease.bytes_ - remaining;
        auto& f = *lease.file_;
        for (auto* u : {&usage_[lease.stage_], &f.usage[lease.stage_]}) {
            u->bytes -= delta;
            if (close) {
                --u->leases;
                if (lease.deferred_) u->deferred.erase(u->deferred.find(lease.deferred_));
                u->executing-=lease.executing_;
            }
        }
        used_ -= delta;
        f.bytes -= delta;
        lease.bytes_ = remaining;
        cv_.notify_all();
    }
    void grow_result(MemoryLease& lease, uint64_t extra) {
        throw_if_cancelled();
        std::lock_guard<std::mutex> lock(mutex_);
        auto& f = *lease.file_;
        if (lease.stage_ != result) throw std::logic_error("only retained result leases can grow");
        observe(f, result, extra);
        if (extra > result_per_file_ - f.usage[result].bytes)
            reject(f, result, "file result exceeds retained byte limit");
        if (extra > limits_[result] - usage_[result].bytes) {
            ++global_overloads_;
            reject(f, result, "global retained byte limit reached");
        }
        charge(f, result, extra);
        lease.bytes_ += extra;
    }
public:
    explicit Budget(const Json& j)
        : timeout_ms_(j.value("wait_timeout_ms", 120000)),
          pages_per_file_(j.value("max_pages_per_file", uint64_t(2))),
          boxes_per_file_(j.value("max_boxes_per_file", uint64_t(64))),
          result_per_file_(j.value("max_result_bytes_per_file", 64 * MiB)),
          limits_{j.value("input_bytes", 2048 * MiB), j.value("page_bytes", 2048 * MiB),
                  j.value("box_bytes", 4096 * MiB), j.value("result_bytes", 512 * MiB),
                  j.value("finalize_bytes", 1024 * MiB)},
          page_per_file_(std::min(limits_[page], j.value("max_page_bytes_per_file", limits_[page]))),
          box_per_file_(std::min(limits_[box], j.value("max_box_bytes_per_file", limits_[box]))) {}
    // Queued crops own their RGB. Protect room for the largest pending
    // workspace, including across files. Running work will return its
    // scratch independently, so it can temporarily use that headroom.
    MemoryLease acquire(const std::shared_ptr<File>& file, Stage stage, uint64_t bytes,
                        uint64_t deferred=0, MemoryLease* promote=nullptr) {
        throw_if_cancelled();
        std::unique_lock<std::mutex> lock(mutex_);
        auto& total = usage_[stage];
        auto& local = file->usage[stage];
        if (!promote) observe(*file, stage, add(bytes,deferred));
        if (deferred>limits_[stage] || bytes>limits_[stage]-deferred)
            reject(*file,stage,"request exceeds stage byte limit");
        if (deferred>file_limit(stage) || bytes>file_limit(stage)-deferred)
            reject(*file,stage,"request exceeds file stage byte limit");

        if (stage == result && bytes != 0) throw std::logic_error("result leases must start empty");
        const auto room = [&](const Usage& u,uint64_t limit) {
            if (bytes>limit-u.bytes) return false;
            return promote || stage!=box ||
                std::max(deferred,u.headroom()) <= limit-u.bytes-bytes+u.executing;
        };
        const auto fits = [&] {
            return room(total,limits_[stage]) && room(local,file_limit(stage)) &&
                (stage != page || local.leases < pages_per_file_) &&
                (stage != box || promote || local.leases < boxes_per_file_);
        };
        if (!fits()) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms_);
            ++total.waiting; ++local.waiting; ++total.waited; ++local.waited;
            while (!fits() && !cancellation_requested() && std::chrono::steady_clock::now() < deadline) {
                const bool global = !room(total,limits_[stage]);
                if (global) ++global_waiters_;
                cv_.wait_until(lock, std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(20)));
                if (global) --global_waiters_;
            }
            --total.waiting; --local.waiting;
            throw_if_cancelled();
            if (!fits()) {
                if (!room(total,limits_[stage])) ++global_overloads_;
                reject(*file, stage, "wait timed out");
            }
        }
        throw_if_cancelled();
        if (promote) {
            for (auto* u:{&total,&local}) {
                u->deferred.erase(u->deferred.find(bytes));
                u->executing+=bytes;
            }
            charge(*file,stage,bytes);
            promote->bytes_+=bytes;
            promote->executing_=bytes;
            promote->deferred_=0;
            return {};
        }
        if (deferred) {
            auto it=total.deferred.insert(deferred);
            try { local.deferred.insert(deferred); }
            catch (...) { total.deferred.erase(it); throw; }
        }
        charge(*file, stage, bytes);
        ++total.leases; ++local.leases;
        MemoryLease lease(this,file,stage,bytes);
        lease.deferred_=deferred;
        return lease;
    }
    void set_source(File& file, uint64_t size, uint64_t expanded) {
        std::lock_guard<std::mutex> lock(mutex_);
        file.source_bytes = size;
        file.expanded_bytes = expanded;
    }
    void set_page_count(File& file, int count) {
        std::lock_guard<std::mutex> lock(mutex_);
        file.pages_total = count;
    }
    std::pair<uint64_t, bool> pressure() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return {global_overloads_, global_waiters_ != 0};
    }
    uint64_t retained(const File& file) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return file.usage[result].bytes;
    }
    Json metrics(const File* file = nullptr) const {
        std::lock_guard<std::mutex> lock(mutex_);
        Json out = {{"enabled", true}, {"bytes", file ? file->bytes : used_},
                    {"peak_bytes", file ? file->peak : peak_}};
        if (file) {
            out["source_bytes"] = file->source_bytes;
            out["pages_total"] = file->pages_total;
            out["zip_declared_expanded_bytes"] = file->expanded_bytes;
        }
        uint64_t limit = 0;
        for (int s = 0; s < stages; ++s) {
            auto item = status(file ? file->usage[s] : usage_[s]);
            item["limit_bytes"] = file ? file_limit(Stage(s)) : limits_[s];
            limit += limits_[s];
            out["stages"][names[s]] = std::move(item);
        }
        if (!file) {
            out["limit_bytes"] = limit;
            out["max_pages_per_file"] = pages_per_file_;
            out["max_boxes_per_file"] = boxes_per_file_;
            out["max_result_bytes_per_file"] = result_per_file_;
        }
        return out;
    }
};
} // namespace memory

inline MemoryLease& MemoryLease::operator=(MemoryLease&& other) noexcept {
    if (this != &other) {
        if (owner_) owner_->release(*this, 0, true);
        owner_ = other.owner_;
        file_ = std::move(other.file_);
        stage_ = other.stage_;
        bytes_ = other.bytes_;
        deferred_=other.deferred_;
        executing_=other.executing_;
        other.owner_ = nullptr;
    }
    return *this;
}
inline MemoryLease::~MemoryLease() { if (owner_) owner_->release(*this, 0, true); }
inline MemoryLease MemoryLease::reserve(memory::Stage stage, uint64_t bytes) const {
    return owner_ ? owner_->acquire(file_, stage, bytes) : MemoryLease{};
}
inline MemoryLease MemoryLease::reserve_crop(uint64_t resident,uint64_t workspace) const {
    return owner_ ? owner_->acquire(file_,memory::box,resident,workspace) : MemoryLease{};
}
inline void MemoryLease::begin_execution() {
    if (owner_ && deferred_) owner_->acquire(file_,memory::box,deferred_,0,this);
}
inline void MemoryLease::require_at_least(uint64_t bytes) const {
    if (owner_ && bytes > bytes_) throw memory::LimitError("decoded page exceeds its memory reservation");
}
inline void MemoryLease::shrink(uint64_t bytes) {
    if (!owner_ || bytes == bytes_) return;
    require_at_least(bytes);
    owner_->release(*this, bytes, false);
}
inline void MemoryLease::retain(uint64_t extra) { if (owner_) owner_->grow_result(*this, extra); }
} // namespace omniocr
