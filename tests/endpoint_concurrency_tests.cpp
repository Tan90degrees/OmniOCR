#include "omniocr/core.hpp"
#include "../src/native_batch.hpp"
#include "../src/backends/http_client.hpp"
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <thread>

using namespace omniocr;
using namespace std::chrono_literals;
namespace {
void check(bool ok,const char* msg) { if (!ok) throw std::runtime_error(msg); }
struct Backend {
    std::mutex mutex;
    std::condition_variable ready;
    bool blocked=true;
    int active=0,peak=0;
    void release() {
        std::lock_guard<std::mutex> lock(mutex);
        blocked=false;
        ready.notify_all();
    }
};
struct Client : Model {
    Backend& state;
    explicit Client(Backend& s):state(s) {}
    Json infer(const Image&,const std::string& prompt) override {
        if (prompt=="overload") throw HttpStatusError(429);
        std::unique_lock<std::mutex> lock(state.mutex);
        state.peak=std::max(state.peak,++state.active);
        state.ready.notify_all();
        state.ready.wait_for(lock,3s,[&]{return !state.blocked;});
        --state.active;
        return {{"text",prompt}};
    }
    bool supports_batch() const override { return true; }
    std::vector<Json> infer_batch(const std::vector<BatchInput>& inputs) override {
        return std::vector<Json>(inputs.size(),infer(*inputs.front().image,"batch"));
    }
};
void limits_and_cancel() {
    Backend backend;
    auto factory=[&](const Json&,size_t){ return std::make_unique<Client>(backend); };
    Json model={{"backend","http_json"},{"endpoint","http://infer"},{"batch_size",4},
                {"max_batch_wait_ms",200},{"max_batch_pixels",2},{"max_batch_bytes",8},
                {"max_pending_bytes",8},{"max_concurrent_requests",3}};
    Json group={{"endpoints",Json::array({"http://infer"})},{"max_concurrent_requests",3},
                {"max_inflight_items",2}};
    ModelRegistry pool({{"a",model},{"b",model}},factory,
        {{"enabled",true},{"groups",{{"shared",group}}}});
    Image image{1,1,{0,0,0}};
    std::atomic<bool> cancel{false};
    auto submit=[&](std::string name,bool cancellable=false) {
        return std::async(std::launch::async,[&,name,cancellable]{
            CancellationScope scope(cancellable ? &cancel : nullptr);
            return pool.infer(name,image,"x");
        });
    };
    auto first=submit("a",true),second=submit("a");
    {
        std::unique_lock<std::mutex> lock(backend.mutex);
        check(backend.ready.wait_for(lock,2s,[&]{return backend.active==1;}),"no batch");
    }
    auto third=submit("b"),fourth=submit("b");
    auto until=std::chrono::steady_clock::now()+1s;
    while (pool.endpoint_metrics()["shared"]["queued"]!=1 && std::chrono::steady_clock::now()<until)
        std::this_thread::sleep_for(5ms);
    auto stats=pool.endpoint_metrics()["shared"];
    check(stats["queued"]==1 && stats["inflight_items"]==2 && stats["inflight"]==1,
          "shared item limit bypassed");
    cancel=true;
    backend.release();
    try { first.get(); throw std::runtime_error("cancelled item succeeded"); } catch (const Cancelled&) {}
    for (auto* f:{&second,&third,&fourth}) check(f->get()["text"]=="batch","lost sibling");
    bool rejected=false;
    try { pool.infer("a",image,"oversized"); } catch (const std::runtime_error&) { rejected=true; }
    const auto m=pool.scheduler_metrics()["a"]["batch"];
    check(rejected && m["queue_rejected_total"]==1 && m["partial_failed_batches_total"]==1 &&
          m["flush_budget_total"]==1 && m["inflight_batches"]==0,"batch metrics");
    stats=pool.endpoint_metrics()["shared"];
    check(stats["peak_inflight_items"]==2 && stats["inflight_items"]==0 &&
          stats["failed_items_total"]==1,"endpoint items leaked");
    std::vector<native_batch::Item> out(2);
    bool invalid=false;
    try { native_batch::split({Json{{"index",0}},Json{{"index",0}}},out); }
    catch (const std::runtime_error&) { invalid=true; }
    check(invalid,"duplicate indexes accepted");
}
void test() {
    Backend backend;
    auto factory=[&](const Json&,size_t){ return std::make_unique<Client>(backend); };
    const std::string url="http://service/ocr";
    Json rule={{"endpoints",Json::array({url})},{"max_concurrent_requests",2}};
    Json settings={{"enabled",false},{"groups",{{"shared",rule}}}};
    Json model={{"backend","http_json"},{"endpoint",url},{"max_concurrent_requests",1},
                {"inference_aimd",{{"enabled",true},{"initial_concurrency",1}}}};
    Json models={{"a",model},{"b",model},{"c",model}};
    models["c"]["endpoint"]="http://service/other";
    ModelRegistry off(models,factory,settings);
    check(off.endpoint_metrics().empty() && off.scheduler_metrics()["a"]["concurrency_limit"]==1,
          "disabled rule changed model behavior");
    settings["enabled"]=true;
    models["b"]["max_concurrent_requests"]=8;
    models["b"]["batch_size"]=2;
    models["b"]["batch_endpoint"]="http://service/batch";
    models["b"].erase("inference_aimd");
    ModelRegistry registry(models,factory,settings);
    auto stats=registry.scheduler_metrics();
    check(stats["a"]["max_concurrency"]==2 && stats["b"]["max_concurrency"]==2 &&
          stats["c"]["strategy"]=="inference_aimd","override or isolation failed");
    Image image{1,1,{0,0,0}};
    auto submit=[&](std::string id) {
        return std::async(std::launch::async,[&,id]{return registry.infer(id,image,id);});
    };
    auto a=submit("a"), second=submit("a");
    {
        std::unique_lock<std::mutex> lock(backend.mutex);
        check(backend.ready.wait_for(lock,2s,[&]{return backend.active==2;}),
              "model could not borrow the entire endpoint");
    }
    auto third=submit("a");
    const auto queued=std::chrono::steady_clock::now()+1s;
    while (registry.endpoint_metrics()["shared"]["queued"]!=1 &&
           std::chrono::steady_clock::now()<queued) std::this_thread::sleep_for(5ms);
    check(registry.endpoint_metrics()["shared"]["queued"]==1 &&
          registry.scheduler_metrics()["a"]["queued"]==1,"scalar queued outside the shared FIFO");
    auto b=submit("b");
    const auto deadline=std::chrono::steady_clock::now()+1s;
    while (registry.endpoint_metrics()["shared"]["queued"]!=2 &&
           std::chrono::steady_clock::now()<deadline) std::this_thread::sleep_for(5ms);
    check(registry.endpoint_metrics()["shared"]["queued"]==2,"batch escaped the shared limit");
    backend.release();
    check(a.get()["text"]=="a" && second.get()["text"]=="a" && third.get()["text"]=="a" && b.get()["text"]=="batch",
          "misrouted shared response");
    auto group=registry.endpoint_metrics()["shared"];
    check(backend.peak==2 && group["completed_total"]==4 && group["inflight"]==0,
          "endpoint oversubscribed or leaked");
    settings["groups"]["shared"]["inference_aimd"]={{"enabled",true},{"initial_concurrency",2}};
    ModelRegistry adaptive(models,factory,settings);
    try { adaptive.infer("a",image,"overload"); } catch (const HttpStatusError&) {}
    adaptive.infer("b",image,"ok");
    group=adaptive.endpoint_metrics()["shared"];
    check(group["concurrency_limit"]==1 && group["inference_aimd"]["overloads_total"]==1 &&
          group["completed_total"]==2 && group["failed_total"]==1,"shared AIMD feedback failed");
}
}
int main() {
    try { test(); limits_and_cancel(); }
    catch (const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
}
