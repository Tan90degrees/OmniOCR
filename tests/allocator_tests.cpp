#include "../src/heap_monitor.hpp"
#include <iostream>
#include <stdexcept>
using namespace omniocr;
void check(bool condition,const char* message) {
    if (!condition) throw std::runtime_error(message);
}
int main() {
    heap::initialize();
    constexpr size_t size=512*1024;
    HeapMonitor monitor(Json{{"image_cache_bytes",2*size}});
    auto& cache=image_cache();
    for (int i=0;i<3;++i) cache.recycle(std::vector<uint8_t>(size));
    check(cache.metrics()["cached_bytes"]==2*size,"cache exceeded byte cap");
    auto a=cache.take(size);
    auto b=cache.take(size+3);
    check(cache.metrics()["hits"]==1 && a.size()==size && b.size()==size+3,"exact reuse");
    cache.recycle(std::move(a));
    auto now=std::chrono::steady_clock::now();
    monitor.sample({91,100},now);
    check(cache.metrics()["cached_bytes"]==0,"pressure did not drain cache");
    cache.recycle(std::move(b));
    check(cache.metrics()["cached_bytes"]==0,"cache refilled under pressure");
    monitor.sample({95,100},now+std::chrono::seconds(1));
    monitor.sample({75,100},now+std::chrono::seconds(2));
    auto high=monitor.metrics();
    std::cout<<high.dump()<<std::endl;
    check(high.at("pressure")==true,"lost hysteresis");
    monitor.sample({69,100},now+std::chrono::seconds(3));
    auto low=monitor.metrics();
    check(!low.at("pressure").get<bool>(),"pressure did not recover");
#ifdef OMNIOCR_JEMALLOC
    check(high["name"]=="jemalloc" && high["stats_available"]==true &&
          high["purges_total"]==1 && high["control_errors_total"]==0,"jemalloc controls failed");
    check(high["dirty_decay_ms"]==250 && low["dirty_decay_ms"]==2000 &&
          low["background_thread"]==true && low["arenas"]==32,"jemalloc policy mismatch");
#else
    check(low["name"]=="system" && !low.contains("allocated_bytes"),"fabricated system stats");
#endif
    cache.configure(0);
    cache.recycle(std::vector<uint8_t>(size));
    check(cache.metrics()["cached_bytes"]==0,"disabled cache retained a buffer");
}
