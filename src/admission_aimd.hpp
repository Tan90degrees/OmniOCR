#pragma once
#include "omniocr/core.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <stdexcept>
#include <string>

namespace omniocr {
// Called under the server scheduler lock. HTTP slots, file leases and model
// leases are independent hard bounds. The controller never cancels a job.
class AdmissionAimd {
public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    struct Pressure {
        std::optional<uint64_t> used, limit;
        uint64_t budget_overloads = 0;
        bool budget_waiting = false;
    };
    struct Settings {
        bool enabled;
        size_t minimum, initial, maximum, step, min_samples;
        int window_ms, sample_ms, settle_ms, reprobe_ms, cooldown_ms;
        double gain, backoff, memory_high, memory_recover, memory_stop;
        explicit Settings(const Json& j, size_t hard_max)
            : enabled(j.value("enabled", false)),
              minimum(j.value("min_concurrency", size_t(1))),
              initial(j.value("initial_concurrency", std::min<size_t>(4, hard_max))),
              maximum(j.value("max_concurrency", hard_max)),
              step(j.value("additive_step", size_t(2))), min_samples(j.value("min_samples", size_t(8))),
              window_ms(j.value("window_ms", 5000)), sample_ms(j.value("sample_interval_ms", 500)),
              settle_ms(j.value("settle_ms", 1000)), reprobe_ms(j.value("reprobe_ms", 30000)),
              cooldown_ms(j.value("cooldown_ms", 3000)),
              gain(j.value("min_throughput_gain", .05)), backoff(j.value("backoff_ratio", .7)),
              memory_high(j.value("memory_high_ratio", .85)), memory_recover(j.value("memory_recover_ratio", .75)),
              memory_stop(j.value("memory_stop_ratio", .95)) {
            if (minimum < 1 || minimum > initial || initial > maximum || maximum > hard_max ||
                sample_ms > window_ms || gain <= 0 || gain >= 1 || backoff <= 0 || backoff >= 1 ||
                !(memory_recover > 0 && memory_recover < memory_high && memory_high < memory_stop && memory_stop <= 1))
                throw std::runtime_error("invalid server.admission_aimd limits, intervals or ratios");
        }
    };
private:
    Settings cfg_;
    size_t limit_, active_ = 0, previous_limit_ = 0;
    enum class Phase { SlowStart, Probe, Hold, Backoff } phase_ = Phase::SlowStart;
    Time since_, last_, idle_since_, next_probe_, next_decrease_;
    Clock::duration saturated_{};
    uint64_t pages_ = 0, last_pages_ = 0, increases_ = 0, decreases_ = 0,
        rejections_ = 0, critical_rejections_ = 0, budget_overloads_ = 0;
    double base_rate_ = 0, last_rate_ = 0, last_saturation_ = 0, last_gain_ = 0;
    bool memory_pressure_ = false, critical_ = false, budget_waiting_ = false;
    Pressure pressure_;
    const char* reason_ = "initial";

    void reset(Time now, int delay_ms = 0) {
        since_ = now + std::chrono::milliseconds(delay_ms);
        last_ = now;
        saturated_ = {};
        pages_ = 0;
    }
    void change(size_t next, Phase phase, const char* reason, Time now) {
        if (next > limit_) ++increases_;
        if (next < limit_) ++decreases_;
        limit_ = next;
        phase_ = phase;
        reason_ = reason;
        reset(now, cfg_.settle_ms);
    }
    void hold(Time now, const char* reason) {
        phase_ = Phase::Hold;
        reason_ = reason;
        next_probe_ = now + std::chrono::milliseconds(cfg_.reprobe_ms);
    }
    size_t decreased(size_t count) const {
        return std::max(cfg_.minimum, size_t(std::floor(count * cfg_.backoff)));
    }
    void increase(double rate, Time now, bool slow) {
        previous_limit_ = limit_;
        base_rate_ = rate;
        const auto next = std::min(cfg_.maximum, slow ? limit_ * 2 : limit_ + cfg_.step);
        change(next, slow ? Phase::SlowStart : Phase::Probe, slow ? "slow_start" : "additive_probe", now);
    }
    void advance(Time now) {
        if (now > since_ && active_ == limit_)
            saturated_ += now - std::max(last_, since_);
        last_ = now;
    }
public:
    AdmissionAimd(const Settings& settings, Time now = Clock::now())
        : cfg_(settings), limit_(settings.initial), since_(now), last_(now), idle_since_(now),
          next_probe_(now), next_decrease_(now) {}
    size_t limit() const { return limit_; }
    int sample_interval_ms() const { return cfg_.sample_ms; }
    bool critical() const { return critical_; }
    void rejection(bool critical) { critical ? ++critical_rejections_ : ++rejections_; }
    void active(size_t count, Time now = Clock::now()) {
        advance(now);
        if (active_ != 0 && count == 0) idle_since_ = now;
        if (active_ == 0 && count != 0 && now - idle_since_ >= std::chrono::milliseconds(cfg_.window_ms)) {
            reset(now);
            // A new burst can have a different file mix. Compare against a
            // fresh baseline; a brief replacement gap is not a new burst.
            previous_limit_ = 0;
            base_rate_ = 0;
        }
        active_ = count;
    }
    void completed_page(Time now = Clock::now()) {
        if (now >= since_) ++pages_;
    }
    void sample(const Pressure& p, Time now = Clock::now()) {
        advance(now);
        pressure_ = p;
        const bool measured = p.used && p.limit && *p.limit > 0;
        const auto ratio = measured ? double(*p.used) / *p.limit : 0.;
        if (measured) {
            memory_pressure_ = ratio >= cfg_.memory_high || (memory_pressure_ && ratio > cfg_.memory_recover);
            critical_ = ratio >= cfg_.memory_stop || (critical_ && ratio > cfg_.memory_high);
        }
        budget_waiting_ = p.budget_waiting;
        const bool overload = p.budget_overloads > budget_overloads_;
        budget_overloads_ = p.budget_overloads;
        if (memory_pressure_ || overload) {
            if (now >= next_decrease_) {
                change(decreased(limit_), Phase::Backoff,
                       memory_pressure_ ? "cgroup_memory_pressure" : "global_budget_overload", now);
                next_decrease_ = now + std::chrono::milliseconds(cfg_.cooldown_ms);
            } else reset(now);
            previous_limit_ = 0;
            base_rate_ = 0;
            return;
        }
        if (now < next_decrease_ || now < since_) return;
        if (phase_ == Phase::Backoff) {
            hold(now, "backoff_recovery");
            // Allow one additive probe after a fresh saturated window.
            next_probe_ = now;
            reset(now);
            return;
        }
        const auto elapsed = now - since_;
        if (elapsed < std::chrono::milliseconds(cfg_.window_ms)) return;
        const double seconds = std::chrono::duration<double>(elapsed).count();
        last_saturation_ = std::chrono::duration<double>(saturated_).count() / seconds;
        if (last_saturation_ < .6 || budget_waiting_ || active_ > limit_) {
            reset(now);
            return;
        }
        if (pages_ < cfg_.min_samples) {
            // Support slow workloads without accumulating stale comparison data.
            if (elapsed >= std::chrono::milliseconds(6LL * cfg_.window_ms)) reset(now);
            return;
        }
        last_pages_ = pages_;
        const double rate = last_rate_ = pages_ / seconds;
        reset(now);
        last_gain_ = base_rate_ > 0 ? rate / base_rate_ - 1 : 0;
        if (previous_limit_) {
            const auto previous = previous_limit_;
            previous_limit_ = 0;
            base_rate_ = 0;
            if (last_gain_ < -cfg_.gain) {
                change(std::min(previous, decreased(limit_)), Phase::Hold, "throughput_regression", now);
                hold(now, "throughput_regression");
                return;
            }
            if (last_gain_ < cfg_.gain) {
                change(previous, Phase::Hold, "throughput_flat", now);
                hold(now, "throughput_flat");
                return;
            }
        }
        if (limit_ == cfg_.maximum) { hold(now, "at_maximum"); return; }
        if (phase_ != Phase::Hold || now >= next_probe_)
            increase(rate, now, phase_ == Phase::SlowStart);
    }
    Json metrics(Time now = Clock::now()) const {
        const char* phase = phase_ == Phase::SlowStart ? "slow_start" : phase_ == Phase::Probe ? "probe" :
                            phase_ == Phase::Hold ? "hold" : "backoff";
        const bool measured = pressure_.used && pressure_.limit && *pressure_.limit > 0;
        return {{"enabled", true}, {"limit", limit_}, {"inflight", active_}, {"min_concurrency", cfg_.minimum},
            {"max_concurrency", cfg_.maximum}, {"phase", phase}, {"last_reason", reason_},
            {"window_pages", last_pages_}, {"window_pages_per_second", last_rate_},
            {"window_saturation_ratio", last_saturation_}, {"throughput_gain", last_gain_},
            {"increases_total", increases_}, {"decreases_total", decreases_}, {"rejected_total", rejections_},
            {"critical_rejected_total", critical_rejections_}, {"global_budget_overloads_total", budget_overloads_},
            {"global_budget_waiting", budget_waiting_}, {"memory_pressure", memory_pressure_}, {"critical", critical_},
            {"cgroup_memory_available", measured},
            {"cgroup_memory_used_bytes", pressure_.used ? Json(*pressure_.used) : Json(nullptr)},
            {"cgroup_memory_limit_bytes", pressure_.limit ? Json(*pressure_.limit) : Json(nullptr)},
            {"cooldown_remaining_ms", std::max<int64_t>(0,
                std::chrono::duration_cast<std::chrono::milliseconds>(next_decrease_ - now).count())}};
    }
};
} // namespace omniocr
