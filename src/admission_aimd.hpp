#pragma once
#include "omniocr/core.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <stdexcept>
#include <string>

namespace omniocr {
// Called under one model pool mutex, limits HTTP calls, optimizes successful items per second.
class InferenceAimd {
public:
    using Clock = std::chrono::steady_clock;
    using Time = Clock::time_point;
    struct Settings {
        bool enabled;
        size_t minimum, initial, maximum, step, min_samples;
        int window_ms, settle_ms, reprobe_ms, cooldown_ms;
        double gain, backoff;
        explicit Settings(const Json& j, size_t hard_max)
            : enabled(j.value("enabled", false)),
              minimum(j.value("min_concurrency", size_t(1))),
              initial(j.value("initial_concurrency", std::min<size_t>(4, j.value("max_concurrency", hard_max)))),
              maximum(j.value("max_concurrency", hard_max)),
              step(j.value("additive_step", size_t(2))), min_samples(j.value("min_samples", size_t(8))),
              window_ms(j.value("window_ms", 1500)),
              settle_ms(j.value("settle_ms", 300)), reprobe_ms(j.value("reprobe_ms", 30000)),
              cooldown_ms(j.value("cooldown_ms", 3000)),
              gain(j.value("min_throughput_gain", .05)), backoff(j.value("backoff_ratio", .7)) {
            if (minimum < 1 || minimum > initial || initial > maximum || maximum > hard_max ||
                window_ms < 1 || !step || !min_samples || gain <= 0 || gain >= 1 || backoff <= 0 || backoff >= 1)
                throw std::runtime_error("invalid inference_aimd limits, intervals or ratios");
        }
    };
private:
    Settings cfg_;
    size_t limit_, active_ = 0, previous_limit_ = 0;
    enum class Phase { SlowStart, Probe, Hold, Backoff } phase_ = Phase::SlowStart;
    Time since_, last_, idle_since_, next_probe_, next_decrease_;
    Clock::duration saturated_{};
    uint64_t items_ = 0, last_items_ = 0, requests_ = 0, last_requests_ = 0, increases_ = 0, decreases_ = 0,
        overloads_ = 0;
    double last_item_rate_ = 0, base_rate_ = 0, last_rate_ = 0, last_saturation_ = 0, last_gain_ = 0;
    double stable_rate_=0;
    unsigned weak_windows_=0;
    size_t recovery_cap_=0;
    void forget() {
        weak_windows_=0;
        stable_rate_=0;
        previous_limit_=0;
        base_rate_=0;
        recovery_cap_=0;
    }
    const char* reason_ = "initial";

    void reset(Time now, int delay_ms = 0) {
        since_ = now + std::chrono::milliseconds(delay_ms);
        last_ = now;
        saturated_ = {};
        items_ = requests_ = 0;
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
    void probe_down(double rate,Time now) {
        weak_windows_=0;
        if (!recovery_cap_) recovery_cap_=limit_;
        previous_limit_=limit_;
        base_rate_=rate;
        change(decreased(limit_),Phase::Probe,"down_probe",now);
    }
    void advance(Time now) {
        if (now > since_ && active_ == limit_)
            saturated_ += now - std::max(last_, since_);
        last_ = now;
    }
public:
    InferenceAimd(const Settings& settings, Time now = Clock::now())
        : cfg_(settings), limit_(settings.initial), since_(now), last_(now), idle_since_(now),
          next_probe_(now), next_decrease_(now) {}
    size_t limit() const { return limit_; }
    void active(size_t count, Time now = Clock::now()) {
        advance(now);
        if (active_ != 0 && count == 0) idle_since_ = now;
        if (active_ == 0 && count != 0 && now - idle_since_ >= std::chrono::milliseconds(cfg_.window_ms)) {
            reset(now);
            // A new burst can have a different file mix. Compare against a
            // fresh baseline; a brief replacement gap is not a new burst.
            forget();
        }
        active_ = count;
    }
    void complete(bool success, bool overloaded, Time now = Clock::now(), size_t items = 1) {
        advance(now);
        if (overloaded) {
            ++overloads_;
            if (now >= next_decrease_) {
                change(decreased(limit_), Phase::Backoff, "backend_overload", now);
                next_decrease_ = now + std::chrono::milliseconds(cfg_.cooldown_ms);
                forget();
            }
            return;
        }
        if (success && now >= since_) { ++requests_; items_ += items; }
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
        if (last_saturation_ < .6 || active_ > limit_) {
            weak_windows_=0;
            reset(now);
            return;
        }
        if (requests_ < cfg_.min_samples) {
            // Support slow workloads without accumulating stale comparison data.
            if (elapsed >= std::chrono::milliseconds(6LL * cfg_.window_ms)) reset(now);
            return;
        }
        last_requests_ = requests_;
        last_items_ = items_;
        last_rate_ = requests_ / seconds;
        const double rate = last_item_rate_ = items_ / seconds;
        reset(now);
        last_gain_ = base_rate_ > 0 ? rate / base_rate_ - 1 : 0;
        if (previous_limit_) {
            const auto previous = previous_limit_;
            const double prior=base_rate_;
            previous_limit_ = 0;
            base_rate_ = 0;
            if (previous>limit_) {
                // A reversible downward trial, not an overload response.
                if (last_gain_ < -cfg_.gain) {
                    stable_rate_=prior;
                    change(previous,Phase::Hold,"down_probe_reverted",now);
                    hold(now,"down_probe_reverted");
                    return;
                }
                stable_rate_=rate;
                if (last_gain_ >= cfg_.gain && limit_>cfg_.minimum) {
                    probe_down(rate,now);
                    return;
                }
                hold(now,"down_probe_accepted");
                return;
            }
            if (last_gain_ < cfg_.gain) {
                const bool regression=last_gain_ < -cfg_.gain;
                const auto next=regression ? std::min(previous,decreased(limit_)) : previous;
                stable_rate_=next==previous ? prior : 0;
                const char* why=regression ? "throughput_regression" : "throughput_flat";
                change(next,Phase::Hold,why,now);
                hold(now,why);
                return;
            }
            if (phase_==Phase::Probe && limit_>previous+cfg_.step) {
                stable_rate_=rate;
                hold(now,"recovered");
                return;
            }
            // Doubling is wasteful once incremental throughput tapers off.
            if (phase_==Phase::SlowStart && last_gain_<.30) {
                stable_rate_=rate;
                hold(now,"diminishing_returns");
                return;
            }
        }
        if (phase_==Phase::Hold && stable_rate_>0) {
            const double delta=rate/stable_rate_-1;
            if (delta < -std::max(.20,cfg_.gain) && limit_>cfg_.minimum) {
                if (++weak_windows_>=2) probe_down(rate,now);
                return;
            }
            weak_windows_=0;
            if (recovery_cap_>limit_ && delta>.20) {
                previous_limit_=limit_;
                base_rate_=rate;
                change(std::min(recovery_cap_,2*limit_),Phase::Probe,"recovery_probe",now);
                recovery_cap_=0;
                return;
            }
        }
        stable_rate_=rate;
        if (limit_ == cfg_.maximum) { hold(now, "at_maximum"); return; }
        if (phase_ != Phase::Hold || now >= next_probe_)
            increase(rate, now, phase_ == Phase::SlowStart);
    }
    Json metrics(Time now = Clock::now()) const {
        const char* phase = phase_ == Phase::SlowStart ? "slow_start" : phase_ == Phase::Probe ? "probe" :
                            phase_ == Phase::Hold ? "hold" : "backoff";
        return {{"enabled", true}, {"limit", limit_}, {"inflight", active_}, {"min_concurrency", cfg_.minimum},
            {"max_concurrency", cfg_.maximum}, {"phase", phase}, {"last_reason", reason_},
            {"window_items", last_items_}, {"window_items_per_second", last_item_rate_},
            {"window_requests", last_requests_}, {"window_requests_per_second", last_rate_},
            {"window_saturation_ratio", last_saturation_}, {"throughput_gain", last_gain_},
            {"increases_total", increases_}, {"decreases_total", decreases_}, {"overloads_total", overloads_},
            {"cooldown_remaining_ms", std::max<int64_t>(0,
                std::chrono::duration_cast<std::chrono::milliseconds>(next_decrease_ - now).count())}};
    }
};
} // namespace omniocr
