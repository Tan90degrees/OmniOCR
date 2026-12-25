// Standalone admission benchmark. Link against the same core as the server.
#include "omniocr/core.hpp"
#include "../src/memory_budget.hpp"
#include <chrono>
#include <iostream>
#include <thread>
using namespace omniocr;
using namespace std::chrono;
struct Echo final : Model {
    Json infer(const Image&,const std::string& prompt) override {
        std::this_thread::sleep_for(milliseconds(2));
        return prompt;
    }
};
int main() {
    using namespace memory;
    // Hold all queued crops until the snapshot. No RSS allocation is simulated.
    for (bool split:{false,true}) {
        Budget budget({{"box_bytes",4096*MiB},{"wait_timeout_ms",1}});
        auto file=std::make_shared<File>();
        auto pageLease=budget.acquire(file,page,1);
        std::vector<MemoryLease> crops;
        for (int i=0;i<64;++i) {
            try {
                crops.push_back(split ? pageLease.reserve_crop(MiB,128*MiB)
                                      : pageLease.reserve(box,129*MiB));
                if (i<8) crops.back().begin_execution();
            } catch (const LimitError&) { break; }
        }
        const auto live=budget.metrics()["stages"]["box"];
        std::cout<<"split="<<split<<" admitted="<<crops.size()<<" charged_MiB="
                 <<live.at("bytes").get<uint64_t>()/MiB<<std::endl;
        if (crops.size()!=(split?64:31)) return 1;
        crops.clear();
        if (budget.metrics()["bytes"]!=1) return 1;
    }
    for (bool shared:{false,true}) {
        Json model={{"backend","http_json"},{"max_concurrent_requests",8},{"endpoint","http://echo"}};
        Json group={{"max_concurrent_requests",8},{"endpoints",Json::array({"http://echo"})}};
        ModelRegistry registry({{"ocr",model}},[](const Json&,size_t){return std::make_unique<Echo>();},
            {{"enabled",shared},{"groups",{{"all",group}}}});
        const Image image{1,1,{0,0,0}};
        auto start=steady_clock::now();
        std::vector<std::thread> threads;
        for (int i=0;i<32;++i) threads.emplace_back([&,i]{
            for (int j=0;j<100;++j) {
                auto id=std::to_string(i*100+j);
                if (registry.infer("ocr",image,id)!=id) std::terminate();
            }
        });
        for (auto& thread:threads) thread.join();
        std::cout<<"shared="<<shared<<" items/s="<<3200/duration<double>(steady_clock::now()-start).count()<<std::endl;
    }
}
