#include "omniocr/core.hpp"
#include "../src/backends/http_client.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iostream>
#include <mutex>
#include <thread>
using namespace omniocr;
using Clock=std::chrono::steady_clock;
using namespace std::chrono_literals;

namespace {
struct Load {
    int knee, fault, tail;
    double base, penalty, drop, restore;
    Clock::time_point start;
    std::mutex mutex;
    int active=0, peak=0, errors=0, completed=0;
    double area=0, last=0;
    std::vector<double> latency;
    explicit Load(const Json& j): knee(j.value("knee",48)), fault(j.value("fault_every",0)),
        tail(j.value("tail_every",0)), base(j.value("base_ms",12.)), penalty(j.value("penalty",1.)),
        drop(j.value("drop_s",-1.)), restore(j.value("restore_s",-1.)) {
        if (knee<1 || base<=0 || penalty<0 || fault<0 || tail<0 ||
            (drop>=0 && restore<=drop)) throw std::runtime_error("invalid load");
    }
    double elapsed() const {return std::chrono::duration<double>(Clock::now()-start).count();}
    double tick() {
        double now=elapsed();
        area+=(now-last)*active;
        last=now;
        return now;
    }
    Json call(const std::string& id) {
        const int index=std::stoi(id)+1;
        const bool fail=fault && index%fault==0;
        double begin,ms;
        {
            std::lock_guard<std::mutex> lock(mutex);
            begin=tick();
            peak=std::max(peak,++active);
            const double capacity=drop>=0 && begin>=drop && begin<restore ? .5 : 1.;
            const double x=active/(capacity*knee);
            const double excess=std::max(0.,x-1.);
            ms=base*(std::max(1.+x,2*x)+penalty*excess*excess);
            if (tail && index%tail==0) ms*=6;
        }
        std::this_thread::sleep_for(std::chrono::duration<double,std::milli>(ms));
        {
            std::lock_guard<std::mutex> lock(mutex);
            latency.push_back((tick()-begin)*1000);
            --active;
            if (fail) ++errors;
            else ++completed;
        }
        if (fail) {
            switch ((index/fault)%3) {
            case 1: throw HttpStatusError(429);
            case 2: throw HttpStatusError(503);
            default: throw HttpTransportError(HttpTransportError::Timeout,"injected timeout");
            }
        }
        return {{"text","id"+id}};
    }
};
struct Echo:Model {
    Load& load;
    explicit Echo(Load& l):load(l){}
    Json infer(const Image&,const std::string& p) override {return load.call(p);}
};
void check(bool ok,const std::string& msg) {if (!ok) throw std::runtime_error(msg);}
void run(const Json& j) {
    Load load(j);
    const auto layer=j.at("layer").get<std::string>();
    const int cap=j.value("cap",128), count=j.value("items",2048);
    const int seconds=j.value("seconds",0);
    check(cap>=1 && cap<=128 && count>0 && seconds>=0,"invalid run");
    Json ocr={{"backend","http_json"},{"endpoint","http://unused"},{"max_concurrent_requests",cap}};
    if (j.contains("aimd")) ocr["inference_aimd"]=j.at("aimd");
    ModelFactory factory=[&](const Json& config,size_t)->std::unique_ptr<Model>{
#ifndef BENCH_POOL_ONLY
        if (config.contains("response")) return make_model(config,0);
#endif
        return std::make_unique<Echo>(load);
    };
    Json trace=Json::array();
    int expected=count;
    double wall=0;
    if (layer=="raw" || layer=="pool") {
        check(layer=="pool" || !j.contains("aimd"),"raw has no controller");
        std::unique_ptr<ModelRegistry> pool;
        if (layer=="pool") pool=std::make_unique<ModelRegistry>(Json{{"ocr",ocr}},factory);
        std::atomic<int> next{0}, bad{0}, ready{0};
        std::atomic<bool> go{false};
        std::vector<std::thread> threads;
        Image image{1,1,{1,2,3}};
        for (int i=0;i<cap;++i) threads.emplace_back([&]{
            ++ready;
            while (!go) std::this_thread::sleep_for(100us);
            for (;;) {
                if (seconds && load.elapsed()>=seconds) break;
                int n=next++;
                if (!seconds && n>=count) break;
                const auto id=std::to_string(n);
                try {
                    auto out=pool ? pool->infer("ocr",image,id) : load.call(id);
                    if (out.at("text")!="id"+id) ++bad;
                } catch (const HttpStatusError&) {}
                  catch (const HttpTransportError&) {}
                  catch (...) {++bad;}
            }
        });
        while (ready<cap) std::this_thread::sleep_for(100us);
        load.start=Clock::now();
        go=true;
        int previous=0;
        double last=0;
        for (int t=1;t<=seconds;++t) {
            std::this_thread::sleep_until(load.start+std::chrono::seconds(t));
            Json info=pool ? pool->scheduler_metrics().at("ocr").at("inference_aimd") : Json::object();
            std::lock_guard<std::mutex> lock(load.mutex);
            double now=load.elapsed();
            trace.push_back({{"s",t},{"limit",info.value("limit",cap)},{"active",load.active},
                {"reason",info.value("last_reason","fixed")},{"rate",(load.completed-previous)/(now-last)}});
            previous=load.completed;
            last=now;
        }
        for (auto& thread:threads) thread.join();
        wall=load.elapsed();
        if (seconds) expected=next;
        check(!bad,"unexpected model failure or wrong id");
        if (pool) {
            auto stats=pool->scheduler_metrics().at("ocr");
            check(stats["inflight"]==0 && stats["queued"]==0 && stats["failed_total"]==load.errors,"pool accounting");
        }
    }
#ifndef BENCH_POOL_ONLY
    else if (layer=="page" || layer=="file") {
        const int pages=j.at("pages"), per=j.at("boxes"), docs=j.at("docs");
        check(!seconds && !load.fault && pages>0 && per>0 && docs>0 && count==pages*per*docs,"invalid corpus");
        Json boxes=Json::array(),routes=Json::object();
        for (int i=0;i<per;++i) {
            const auto label="box-"+std::to_string(i);
            boxes.push_back({{"type",label},{"bbox",{0.,double(i)/per,1.,double(i+1)/per}},{"order",i}});
            routes[label]={{"model","ocr"},{"prompt",std::to_string(i)}};
        }
        const int workers=j.value("page_workers",4);
        Json config={{"version",1},{"layout",{{"provider","normalized"},{"model","layout"},{"coordinates","normalized"}}},
            {"models",{{"layout",{{"backend","mock"},{"response",{{"boxes",boxes}}}}},{"ocr",ocr}}},
            {"execution",{{"page_workers",workers},{"box_workers",8},{"document_workers",4},
                          {"async_recognition",{{"enabled",true}}}}},{"routes",routes}};
        Pipeline pipeline(config,factory);
        TempDir temp;
        std::vector<BatchJob> jobs;
        for (int i=0;i<docs;++i) jobs.push_back({j.at("input").get<std::string>(),temp.path/std::to_string(i)});
        load.start=Clock::now();
        auto results=pipeline.run_batch(jobs);
        for (int i=0;i<docs;++i) {
            auto& result=results.at(i);
            check(result.error.empty(),result.error);
            check(int(result.document.pages.size())==pages,"page count");
            for (auto& page:result.document.pages) {
                check(int(page.regions.size())==per,"box count");
                for (int k=0;k<per;++k) check(page.regions[k].text=="id"+std::to_string(k),"wrong region");
            }
            write_outputs(result.document,jobs[i].output_dir,"both");
        }
        wall=load.elapsed();
        check(pipeline.recognition_metrics()["admitted"]==0,"recognition leak");
    }
#endif
    else throw std::runtime_error("unknown layer");
    check(!load.active && load.peak<=cap && load.completed+load.errors==expected && expected>0,"lost calls");
    if (layer=="pool" || layer=="raw")
        check(load.errors==(load.fault ? expected/load.fault : 0),"fault count");
    std::sort(load.latency.begin(),load.latency.end());
    Json row={{"case",j},{"wall_s",wall},{"good",load.completed},{"errors",load.errors},
              {"box_s",load.completed/wall},{"backend_p95_ms",load.latency.at(size_t(std::ceil(expected*.95))-1)},
              {"mean_active",load.area/wall},{"peak",load.peak},{"trace",trace}};
    std::cout<<"BENCH "<<row.dump()<<std::endl;
}
}
int main(int argc,char** argv) {
    try {
        check(argc==2,"expected case array JSON path");
        std::ifstream in(argv[1]);
        Json cases;
        in>>cases;
        check(cases.is_array() && !cases.empty(),"missing cases");
        for (const auto& j:cases) run(j);
    } catch (const std::exception& e) {std::cerr<<e.what()<<std::endl;return 1;}
}
