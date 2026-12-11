#pragma once
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace omniocr {
class CgroupMemory {
    struct Source { std::filesystem::path dir; bool v2; };
    std::vector<Source> sources_;
    static bool contains(const std::string& csv, const std::string& name) {
        return ("," + csv + ",").find("," + name + ",") != std::string::npos;
    }
    static std::string unescape(const std::string& in) {
        std::string out;
        for (size_t i = 0; i < in.size(); ++i) {
            if (in[i] == '\\' && i + 3 < in.size() &&
                in[i+1] >= '0' && in[i+1] <= '7' && in[i+2] >= '0' && in[i+2] <= '7' &&
                in[i+3] >= '0' && in[i+3] <= '7') {
                out += char((in[i+1]-'0')*64 + (in[i+2]-'0')*8 + in[i+3]-'0');
                i += 3;
            } else out += in[i];
        }
        return out;
    }
    static std::optional<uint64_t> read(const std::filesystem::path& path) {
        std::string token;
        std::ifstream file(path);
        if (!(file >> token)) return {};
        uint64_t n{};
        const auto r = std::from_chars(token.data(), token.data() + token.size(), n);
        return r.ec == std::errc{} && r.ptr == token.data() + token.size() ? std::optional<uint64_t>(n) : std::nullopt;
    }
public:
    using Sample = std::pair<std::optional<uint64_t>, std::optional<uint64_t>>;
    explicit CgroupMemory(const std::string& dir = {}, std::istream* membership = nullptr, std::istream* mounts = nullptr) {
        if (!dir.empty()) {
            sources_.push_back({dir, true});
            sources_.push_back({dir, false});
            return;
        }
        std::ifstream cg, mountinfo;
        if (!membership) { cg.open("/proc/self/cgroup"); membership = &cg; }
        if (!mounts) { mountinfo.open("/proc/self/mountinfo"); mounts = &mountinfo; }
        std::string v1, v2, line;
        while (std::getline(*membership, line)) {
            const auto first = line.find(':');
            if (first == std::string::npos) continue;
            const auto second = line.find(':', first + 1);
            if (second == std::string::npos) continue;
            const auto controllers = line.substr(first + 1, second - first - 1);
            if (controllers.empty()) v2 = line.substr(second + 1);
            else if (contains(controllers, "memory")) v1 = line.substr(second + 1);
        }
        while (std::getline(*mounts, line)) {
            const auto separator = line.find(" - ");
            if (separator == std::string::npos) continue;
            std::istringstream head(line.substr(0, separator)), tail(line.substr(separator + 3));
            std::string tmp, root, mount, type, opts;
            if (!(head >> tmp >> tmp >> tmp >> root >> mount) || !(tail >> type >> tmp >> opts)) continue;
            const bool unified = type == "cgroup2";
            if (!unified && (type != "cgroup" || !contains(opts, "memory"))) continue;
            const auto& member = unified ? v2 : v1;
            if (member.empty() || member.front() != '/') continue;
            const auto root_path = std::filesystem::path(unescape(root)).lexically_normal();
            const auto mount_path = std::filesystem::path(unescape(mount)).lexically_normal();
            const auto member_path = std::filesystem::path(member).lexically_normal();
            auto relative = member_path.lexically_relative(root_path);
            // Private cgroup namespaces may expose the mount root as "/".
            if ((relative.empty() || *relative.begin() == "..") && member_path == "/") relative = ".";
            if (relative.empty() || relative.is_absolute() || *relative.begin() == "..") continue;
            auto p = (mount_path / relative).lexically_normal();
            if (p.filename().empty()) p = p.parent_path();
            for (;;) {
                sources_.push_back({p, unified});
                if (p == mount_path || p == p.parent_path()) break;
                p = p.parent_path();
            }
        }
    }
    Sample sample() const {
        Sample best;
        double high = -1;
        for (const auto& s : sources_) {
            const auto limit = read(s.dir / (s.v2 ? "memory.max" : "memory.limit_in_bytes"));
            // v1 uses a value close to signed LONG_MAX for "unlimited".
            if (!limit || !*limit || *limit >= (1ULL << 60)) continue;
            const auto used = read(s.dir / (s.v2 ? "memory.current" : "memory.usage_in_bytes"));
            if (!used) continue;
            const double ratio = double(*used) / *limit;
            if (ratio > high) { best = {used, limit}; high = ratio; }
        }
        return best;
    }
};
} // namespace omniocr
