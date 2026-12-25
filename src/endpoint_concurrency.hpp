#pragma once
#include "admission_aimd.hpp"
#include "backends/http_client.hpp"
#include <condition_variable>
#include <deque>
#include <mutex>

namespace omniocr {
// URLs are matched exactly. Never use a URL as a public metrics label.
class EndpointRules {
    std::map<std::string,std::string> names_;
public:
    explicit EndpointRules(const Json& settings) {
        if (!settings.is_object()) throw std::runtime_error("endpoint_concurrency must be an object");
        if (!settings.value("enabled",false)) return;
        for (const auto& [key,_]:settings.items())
            if (key!="enabled" && key!="groups") throw std::runtime_error("unknown endpoint_concurrency key: "+key);
        const auto& groups=settings.at("groups");
        if (!groups.is_object() || groups.empty()) throw std::runtime_error("missing endpoint concurrency groups");
        for (const auto& [name,g]:groups.items()) {
            if (name.empty() || !g.is_object()) throw std::runtime_error("invalid endpoint group");
            for (const auto& [key,_]:g.items())
                if (key!="endpoints" && key!="max_concurrent_requests" && key!="max_inflight_items" && key!="inference_aimd")
                    throw std::runtime_error("unknown endpoint group key: "+key);
            const auto& cap=g.at("max_concurrent_requests");
            if (!cap.is_number_integer() || cap<1 || cap>128) throw std::runtime_error("invalid endpoint concurrency limit");
            if (g.contains("max_inflight_items")) {
                const auto& n=g.at("max_inflight_items");
                if (!n.is_number_integer() || n<1 || n>16384) throw std::runtime_error("invalid endpoint item limit");
            }
            const auto& urls=g.at("endpoints");
            if (!urls.is_array() || urls.empty()) throw std::runtime_error("missing endpoints in "+name);
            for (const auto& item:urls) {
                const auto url=item.get<std::string>();
                if ((url.rfind("http://",0) && url.rfind("https://",0)) || !names_.emplace(url,name).second)
                    throw std::runtime_error("invalid or duplicate endpoint in "+name);
            }
        }
    }
    std::string group(const Json& model) const {
        const auto backend=model.value("backend",std::string{});
        if (names_.empty() || (backend!="http_json" && backend!="http_multipart" && backend!="vllm")) return {};
        std::string name;
        for (auto key:{"endpoint","batch_endpoint"}) {
            if (!model.contains(key)) continue;
            auto it=names_.find(model.at(key).get<std::string>());
            if (it==names_.end()) continue;
            if (!name.empty() && name!=it->second) throw std::runtime_error("conflicting scalar and batch endpoint groups");
            name=it->second;
        }
        return name;
    }
    static Json override_model(Json model,const Json& group) {
        model.erase("adaptive_concurrency");
        model.erase("inference_aimd");
        model.erase("max_inflight_items");
        if (group.contains("max_inflight_items")) model["max_inflight_items"]=group.at("max_inflight_items");
        const int cap=group.at("max_concurrent_requests").get<int>();
        model["max_concurrent_requests"]=cap;
        if (model.contains("instance_overrides") && model.at("instance_overrides").is_array()) {
            auto& slots=model.at("instance_overrides");
            if (slots.size()>size_t(cap)) slots.erase(slots.begin()+cap,slots.end());
        }
        return model;
    }
};

// One gate per named group per registry. Wait without holding a model pool lock.
class EndpointGate {
    using Clock=std::chrono::steady_clock;
    const size_t maximum_, item_cap_;
    size_t items_=0, peak_items_=0;
    uint64_t completed_items_=0, failed_items_=0;
    std::unique_ptr<InferenceAimd> aimd_;
    std::mutex mutex_;
    std::deque<std::condition_variable*> queue_;
    void wake_front() {
        if (!queue_.empty() && active_<limit()) queue_.front()->notify_one();
    }
    uint64_t completed_=0, failed_=0, timeouts_=0;
    size_t active_=0, peak_=0;
    size_t limit() const { return aimd_ ? aimd_->limit() : maximum_; }
    void acquire(Clock::time_point deadline, size_t items) {
        if (!items || items>item_cap_) throw std::runtime_error("invalid endpoint batch size");
        std::unique_lock<std::mutex> lock(mutex_);
        std::condition_variable turn;
        queue_.push_back(&turn);
        try {
            for (;;) {
                throw_if_cancelled();
                const auto now=Clock::now();
                if (now>=deadline) {
                    ++timeouts_;
                    throw std::runtime_error("endpoint acquisition timed out");
                }
                if (queue_.front()==&turn && active_<limit() && items<=item_cap_-items_) break;
                turn.wait_until(lock,std::min(deadline,now+std::chrono::milliseconds(20)));
            }
        } catch (...) {
            queue_.erase(std::find(queue_.begin(),queue_.end(),&turn));
            wake_front();
            throw;
        }
        queue_.pop_front();
        peak_=std::max(peak_,++active_);
        items_+=items;
        peak_items_=std::max(peak_items_,items_);
        if (aimd_) aimd_->active(active_);
        wake_front();
    }
    void release(size_t items,size_t good,bool overloaded) {
        std::lock_guard<std::mutex> lock(mutex_);
        ++completed_;
        if (!good) ++failed_;
        items_-=items;
        completed_items_+=items;
        failed_items_+=items-good;
        --active_;
        if (aimd_) {
            aimd_->complete(good!=0,overloaded,Clock::now(),good);
            aimd_->active(active_);
        }
        wake_front();
    }
public:
    explicit EndpointGate(const Json& group) : maximum_(group.at("max_concurrent_requests").get<size_t>()),
        item_cap_(group.value("max_inflight_items",size_t(16384))) {
        const auto settings=group.value("inference_aimd",Json::object());
        if (settings.value("enabled",false))
            aimd_=std::make_unique<InferenceAimd>(InferenceAimd::Settings(settings,maximum_));
    }
    Json metrics() {
        std::lock_guard<std::mutex> lock(mutex_);
        return {{"max_concurrency",maximum_},{"concurrency_limit",limit()},{"inflight",active_},
            {"max_inflight_items",item_cap_},{"inflight_items",items_},{"peak_inflight_items",peak_items_},
            {"completed_items_total",completed_items_},{"failed_items_total",failed_items_},
            {"peak_inflight",peak_},{"queued",queue_.size()},{"completed_total",completed_},
            {"failed_total",failed_},{"acquisition_timeout_total",timeouts_},
            {"inference_aimd",aimd_ ? aimd_->metrics() : Json{{"enabled",false}}}};
    }
    template<class Call>
    auto run(Clock::time_point deadline,Call call,size_t items=1,const size_t* good=nullptr) {
        acquire(deadline,items);
        struct Lease {
            EndpointGate& gate;
            size_t items, good=0;
            bool overloaded=false;
            ~Lease() { gate.release(items,good,overloaded); }
        } lease{*this,items};
        try {
            auto result=call();
            lease.good=good ? *good : items;
            return result;
        } catch (const HttpStatusError& e) {
            lease.overloaded=e.status==429 || e.status==503;
            throw;
        } catch (const HttpTransportError& e) {
            lease.overloaded=e.kind==HttpTransportError::Timeout && !cancellation_requested();
            throw;
        }
    }
};
}
