#include "../src/page_spool.hpp"
#include "../src/resource_gate.hpp"
#include "../src/admission_aimd.hpp"
#include "../src/cgroup_memory.hpp"
#include <fstream>
#include <iostream>

using namespace omniocr;
using namespace std::chrono_literals;
namespace {
const InferenceAimd::Time start{};
void check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
InferenceAimd::Settings config() {
    return InferenceAimd::Settings(Json{{"min_concurrency", 1}, {"initial_concurrency", 2},
        {"max_concurrency", 8}, {"window_ms", 1000}, {"settle_ms", 0}, {"reprobe_ms", 3000},
        {"cooldown_ms", 1000}, {"min_samples", 2}}, 16);
}
void complete(InferenceAimd& c, int pages, InferenceAimd::Time t) {
    for (int i = 0; i < pages; ++i) c.complete(true,false,t);
}
void item_rate() {
    InferenceAimd c(config(),start);
    c.active(2,start);
    complete(c,5,start+500ms);
    c.complete(true,false,start+1s);
    c.active(4,start+1s);
    c.complete(true,false,start+1500ms,5);
    c.complete(true,false,start+2s,4);
    const auto m=c.metrics(start+2s);
    check(c.limit()==8 && m["window_items_per_second"]==9 && m["window_requests"]==2,
          "fewer calls carrying more successful items must not cause backoff");
}
void explore() {
    InferenceAimd c(config(), start);
    c.active(1, start);
    complete(c, 2, start + 500ms);
    c.complete(true,false,start + 1s);
    check(c.limit() == 2, "unsaturated service must not ramp");
    c.active(2, start + 1s);

    complete(c, 8, start + 1500ms);
    c.complete(true,false,start + 2s);
    check(c.limit() == 4, "slow start should grow on saturated useful output");
    c.active(4, start + 2s);
    complete(c, 8, start + 2500ms);
    c.complete(true,false,start + 3s);
    check(c.limit() == 2 && c.metrics(start + 3s)["last_reason"] == "throughput_flat",
          "flat throughput must return to last effective limit");
    c.active(2, start + 3s);
    for (int t = 4; t <= 6; ++t) {
        complete(c, 8, start + std::chrono::seconds(t) - 10ms);
        c.complete(true,false,start + std::chrono::seconds(t));
    }
    check(c.limit() == 4 && c.metrics(start + 6s)["last_reason"] == "additive_probe",
          "hold must re-probe additively");
    c.active(4, start + 6s);
    complete(c, 4, start + 6500ms);
    c.complete(true,false,start + 7s);
    check(c.limit() == 2 && c.metrics(start + 7s)["last_reason"] == "throughput_regression",
          "throughput regression must cut load");
}
void single_slot_replacement() {
    auto cfg = config();
    cfg.initial = 1;
    InferenceAimd c(cfg, start);
    c.active(1, start);
    for (int i = 1; i <= 4; ++i) {
        const auto now = start + 200ms * i;
        complete(c, 1, now);
        c.active(0, now);
        c.active(1, now + 10ms);
    }
    c.complete(true,false,start + 1s);
    check(c.limit() == 2, "brief idle replacement gaps must not prevent ramp from 1");
}
void silent_drop() {
    auto cfg=config();
    cfg.initial=8;
    InferenceAimd c(cfg,start);
    auto window=[&](int t,int items,size_t active) {
        const auto end=start+std::chrono::seconds(t);
        c.active(active,end-1s);
        complete(c,items-1,end-10ms);
        c.complete(true,false,end);
    };
    window(1,100,8);
    window(2,40,8);
    check(c.limit()==8,"one bad window caused a cut");
    window(3,40,2);
    window(4,40,8);
    check(c.limit()==8,"supply gap counted as saturation");
    window(5,40,8);
    check(c.limit()==5,"silent overload at maximum ignored");
    window(6,25,5);
    check(c.limit()==8,"harmful down probe not reverted");
    window(7,10,8);
    window(8,10,8);
    window(9,10,5);
    check(c.limit()==5,"flat probe should retain lower load");
    window(10,30,5);
    check(c.limit()==8,"capacity recovery did not re-probe");
}
void pressure() {
    auto cfg = config();
    cfg.initial = 8;
    InferenceAimd c(cfg, start);
    c.active(8, start);
    c.complete(false,true,start+300ms);
    check(c.limit()==5,"overload must back off");
    c.complete(false,true,start+500ms);
    check(c.limit()==5,"a burst must not compound cuts");
    ResourceGate gate(Json{{"cpu_cores",4}},8);
    gate.active(3);
    gate.sample(96,100);
    check(gate.critical() && gate.limit()==1,"critical gate");
    gate.sample(80,100);
    check(!gate.critical() && gate.limit()==1,"memory hysteresis");
    gate.sample(70,100,0,false,4);
    check(gate.limit()==3,"CPU pressure");
    gate.sample(70,100,0,false,2);
    check(gate.limit()==8 && c.limit()==5,"independent resource recovery");
}
void streaming_tables() {
    TempDir dir;
    PageSpool spool(dir.path);
    Document doc;
    doc.source="mixed";
    for (int n=1;n<=3;++n) {
        Region r;
        r.box.type="table";
        r.box.reading_order=0;
        r.box.source_index=n;
        r.box.bbox={0,0,100,100};
        r.text="<table><tr><th>H</th></tr><tr><td>"+std::to_string(n)+"</td></tr></table>";
        doc.pages.push_back(Page{n,100,100,{r}});
    }
    for (int n:{2,0,1}) spool.write(doc.pages[n]);
    Json post={{"cross_page_tables",{{"enabled",true}}}};
    spool.finish(3,doc.source,post,0,1<<20);
    postprocess_document(doc,post);
    std::ifstream in(dir.path/"result.json");
    check(Json::parse(in)==document_json(doc),"spooled table chain differs from in-memory output");
    std::ifstream md(dir.path/"result.md");
    check(std::string(std::istreambuf_iterator<char>(md),{})==document_markdown(doc),"markdown ordering");
}
void cgroup() {
    TempDir tmp;
    const auto mount = tmp.path / "memory";
    fs::create_directories(mount / "child");
    auto write = [](const fs::path& p, const char* value) { std::ofstream(p) << value; };
    write(mount / "child/memory.max", "max");
    write(mount / "child/memory.current", "100");
    write(mount / "memory.max", "1000");
    write(mount / "memory.current", "950");
    std::istringstream cg("0::/container/child\n");
    std::istringstream mounts("3 1 0:5 /container " + mount.string() + " rw - cgroup2 cgroup rw\n");
    check(CgroupMemory({}, &cg, &mounts).sample() == CgroupMemory::Sample(950, 1000),
          "unlimited child must inherit visible parent pressure");
    write(mount / "memory.limit_in_bytes", "2048");
    write(mount / "memory.usage_in_bytes", "1536");
    std::istringstream legacy("7:cpu:/x\n6:memory:/docker/container\n");
    std::istringstream legacy_mounts("3 1 0:5 /docker/container " + mount.string() + " rw - cgroup cgroup rw,memory\n");
    check(CgroupMemory({}, &legacy, &legacy_mounts).sample() == CgroupMemory::Sample(1536, 2048),
          "cgroup v1 memory controller mount");
    check(CgroupMemory((tmp.path / "missing").string()).sample() == CgroupMemory::Sample{},
          "missing memory source must remain explicitly unavailable");
}
}
int main() {
    try {
        item_rate();
        explore();
        single_slot_replacement();
        silent_drop();
        pressure();
        streaming_tables();
        cgroup();
        std::cout << "PASS: throughput exploration, memory pressure, cooldown and cgroup detection\n";
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
