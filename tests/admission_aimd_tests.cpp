#include "../src/admission_aimd.hpp"
#include "../src/cgroup_memory.hpp"
#include <fstream>
#include <iostream>

using namespace omniocr;
using namespace std::chrono_literals;
namespace {
const AdmissionAimd::Time start{};
void check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
AdmissionAimd::Settings config() {
    return AdmissionAimd::Settings(Json{{"min_concurrency", 1}, {"initial_concurrency", 2},
        {"max_concurrency", 8}, {"window_ms", 1000}, {"settle_ms", 0}, {"reprobe_ms", 3000},
        {"cooldown_ms", 1000}, {"min_samples", 2}}, 16);
}
void complete(AdmissionAimd& c, int pages, AdmissionAimd::Time t) {
    for (int i = 0; i < pages; ++i) c.completed_page(t);
}
void explore() {
    AdmissionAimd c(config(), start);
    c.active(1, start);
    complete(c, 2, start + 500ms);
    c.sample({}, start + 1s);
    check(c.limit() == 2, "unsaturated service must not ramp");
    c.active(2, start + 1s);
    for (int j = 0; j < 30; ++j) c.rejection(false);
    complete(c, 8, start + 1500ms);
    c.sample({}, start + 2s);
    check(c.limit() == 4, "slow start should grow on saturated useful output");
    c.active(4, start + 2s);
    complete(c, 8, start + 2500ms);
    c.sample({}, start + 3s);
    check(c.limit() == 2 && c.metrics(start + 3s)["last_reason"] == "throughput_flat",
          "flat throughput must return to last effective limit");
    c.active(2, start + 3s);
    for (int t = 4; t <= 6; ++t) {
        complete(c, 8, start + std::chrono::seconds(t) - 10ms);
        c.sample({}, start + std::chrono::seconds(t));
    }
    check(c.limit() == 4 && c.metrics(start + 6s)["last_reason"] == "additive_probe",
          "hold must re-probe additively");
    c.active(4, start + 6s);
    complete(c, 4, start + 6500ms);
    c.sample({}, start + 7s);
    check(c.limit() == 2 && c.metrics(start + 7s)["last_reason"] == "throughput_regression",
          "throughput regression must cut load");
}
void single_slot_replacement() {
    auto cfg = config();
    cfg.initial = 1;
    AdmissionAimd c(cfg, start);
    c.active(1, start);
    for (int i = 1; i <= 4; ++i) {
        const auto now = start + 200ms * i;
        complete(c, 1, now);
        c.active(0, now);
        c.active(1, now + 10ms);
    }
    c.sample({}, start + 1s);
    check(c.limit() == 2, "brief idle replacement gaps must not prevent ramp from 1");
}
void pressure() {
    auto cfg = config();
    cfg.initial = 8;
    AdmissionAimd c(cfg, start);
    c.active(8, start);
    c.sample({96, 100}, start + 300ms);
    check(c.critical() && c.limit() == 5, "critical memory must close admission and reduce limit");
    check(c.metrics(start + 300ms)["inflight"] == 8, "backoff must not cancel existing jobs");
    c.sample({91, 100}, start + 700ms);
    check(c.critical() && c.limit() == 5, "critical hysteresis and cooldown");
    c.sample({80, 100}, start + 1400ms);
    check(!c.critical() && c.limit() == 3, "pressure persists until recovery watermark");
    c.sample({73, 100}, start + 2400ms);
    check(!c.critical() && c.limit() == 3, "recovery must not jump to old limit");
    c.active(3, start + 2400ms);
    complete(c, 10, start + 3s);
    c.sample({73, 100, 0, true}, start + 3400ms);
    check(c.limit() == 3, "global memory wait should inhibit growth");
    c.sample({73, 100, 1}, start + 3500ms);
    check(c.limit() == 2, "global budget exhaustion should reduce limit");
    c.sample({73, 100, 1}, start + 4500ms);
    check(c.limit() == 2, "do not replay old budget pressure");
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
        explore();
        single_slot_replacement();
        pressure();
        cgroup();
        std::cout << "PASS: throughput exploration, memory pressure, cooldown and cgroup detection\n";
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
