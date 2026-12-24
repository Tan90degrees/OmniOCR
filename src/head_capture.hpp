#pragma once
#include "memory_budget.hpp"
#include <atomic>
#include <fstream>

namespace omniocr {
// A job owns this object only on explicit head requests. Files live under
// the same private output directory and follow ordinary cancel/delete cleanup.
struct HeadCapture {
    const uint64_t asset_limit;
    std::atomic<uint64_t> remaining{256 * memory::MiB};
    std::atomic<unsigned> omitted{0};
    explicit HeadCapture(uint64_t limit) : asset_limit(limit) {}

    bool save(const Image& image, const fs::path& dir, const std::string& name) {
        if (!remaining.load()) { ++omitted; return false; }
        auto bytes = image.png();
        auto left = remaining.load();
        do {
            if (bytes.size() > left || bytes.size() > asset_limit) {
                ++omitted;
                return false;
            }
        } while (!remaining.compare_exchange_weak(left, left - bytes.size()));
        fs::create_directories(dir / "assets");
        std::ofstream file(dir / "assets" / name, std::ios::binary);
        file.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
        file.close();
        if (!file) throw std::runtime_error("cannot write head preview");
        return true;
    }
};
}
