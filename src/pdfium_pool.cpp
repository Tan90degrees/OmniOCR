#include "document_reader.hpp"
#include "pdfium_protocol.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <poll.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;

namespace omniocr {
namespace {
using namespace pdfipc;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct Stats {
    std::atomic<uint64_t> starts{}, discarded{}, recycled{}, pages{}, timeouts{}, wait_us{}, render_us{};
};

class Worker {
    int fd_ = -1;
    pid_t pid_ = -1;
    Clock::time_point deadline_;
public:
    unsigned documents = 0;
    bool busy = false;
    ~Worker() { stop(); }
    void stop() {
        if (fd_ < 0) return;
        close(fd_);
        fd_ = -1;
        kill(pid_, SIGKILL);
        while (waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
        documents = 0;
    }
    void start(Stats& stats) {
        if (fd_ >= 0) {
            pollfd p{fd_, POLLIN, 0};
            if (poll(&p, 1, 0) == 0) return;
            stop();
            ++stats.discarded;
        }
        const auto path = fs::read_symlink("/proc/self/exe").parent_path() / "omniocr-pdfium-worker";
        int sockets[2];
        if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets))
            throw std::runtime_error("cannot create PDFium channel");
        posix_spawn_file_actions_t actions;
        int rc = posix_spawn_file_actions_init(&actions);
        if (!rc) {
            rc = posix_spawn_file_actions_adddup2(&actions, sockets[1], STDIN_FILENO);
            char* args[] = {const_cast<char*>(path.c_str()), nullptr};
            if (!rc) rc = posix_spawn(&pid_, args[0], &actions, nullptr, args, environ);
            posix_spawn_file_actions_destroy(&actions);
        }
        close(sockets[1]);
        if (rc) {
            close(sockets[0]);
            throw std::runtime_error("cannot start PDFium worker: " + std::string(std::strerror(rc)));
        }
        fd_ = sockets[0];
        ++stats.starts;
    }
    void begin(int timeout) { deadline_ = Clock::now() + std::chrono::seconds(timeout); }
    void transfer(void* data, size_t length, bool writing = false) {
        auto p = static_cast<char*>(data);
        while (length) {
            throw_if_cancelled();
            if (Clock::now() >= deadline_) {
                throw Timeout();
            }
            auto n = writing ? send(fd_, p, length, MSG_NOSIGNAL | MSG_DONTWAIT)
                             : recv(fd_, p, length, MSG_DONTWAIT);
            if (n > 0) {
                length -= n;
                p += n;
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                pollfd channel{fd_, short(writing ? POLLOUT : POLLIN), 0};
                if (poll(&channel, 1, 25) >= 0 || errno == EINTR) continue;
            }
            throw std::runtime_error("PDFium worker disconnected");
        }
    }
    struct Timeout : std::runtime_error {
        Timeout() : std::runtime_error("PDFium worker timed out") {}
    };
    int32_t status() {
        int32_t code;
        transfer(&code, sizeof(code));
        return code;
    }
    void request(Render r, int timeout) {
        begin(timeout);
        transfer(&r, sizeof(r), true);
        if (status() != ok) throw std::runtime_error("PDFium page rendering failed");
    }
};

class Pool {
    std::mutex mutex_;
    std::condition_variable changed_;
    std::array<Worker, 32> workers_;
    std::deque<uint64_t> waiting_;
    uint64_t ticket_ = 0;
    size_t active_ = 0, peak_ = 0;
public:
    Stats stats;
    Worker& acquire(size_t limit) {
        const auto start = Clock::now();
        std::unique_lock<std::mutex> lock(mutex_);
        const auto id = ticket_++;
        waiting_.push_back(id);
        try {
            while (waiting_.front() != id || active_ >= limit) {
                throw_if_cancelled();
                changed_.wait_for(lock, 25ms);
            }
            throw_if_cancelled();
        } catch (...) {
            waiting_.erase(std::find(waiting_.begin(), waiting_.end(), id));
            changed_.notify_all();
            throw;
        }
        waiting_.pop_front();
        Worker& slot = *std::find_if(workers_.begin(), workers_.end(), [](auto& w) { return !w.busy; });
        slot.busy = true;
        peak_ = std::max(peak_, ++active_);
        stats.wait_us += std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count();
        changed_.notify_all();
        return slot;
    }
    void release(Worker& w) {
        std::lock_guard<std::mutex> lock(mutex_);
        w.busy = false;
        --active_;
        changed_.notify_all();
    }
    Json metrics() {
        std::lock_guard<std::mutex> lock(mutex_);
        return {{"active", active_}, {"peak_active", peak_}, {"waiting", waiting_.size()},
                {"starts", stats.starts.load()}, {"discarded", stats.discarded.load()},
                {"recycled", stats.recycled.load()}, {"pages", stats.pages.load()},
                {"timeouts", stats.timeouts.load()}, {"wait_us", stats.wait_us.load()},
                {"render_us", stats.render_us.load()}};
    }
};
Pool& pool() { static Pool instance; return instance; }

// Never hand a partially consumed protocol stream to the next document.
struct Session {
    Worker& worker;
    bool released = false;
    ~Session() {
        if (!released) {
            worker.stop();
            ++pool().stats.discarded;
            pool().release(worker);
        }
    }
};
} // namespace

Json pdfium_metrics() { return pool().metrics(); }

void read_pdfium(const fs::path& pdf, const Json& settings, const OwnedPageConsumer& consume,
                 const DocumentReadHooks& hooks) {
    const int timeout = settings.value("timeout_seconds", 120);
    const int dpi = settings.value("dpi", 150);
    const auto pixels = settings.value("max_pixels", uint64_t(40000000));
    const auto limit = settings.value("max_pages", 1000u);
    const auto workers = settings.value("pdfium_workers", 4u);
    const auto recycle = settings.value("pdfium_max_documents", 256u);
    auto path = pdf.string();
    if (path.empty() || path.size() > 4096 || path.find('\0') != std::string::npos ||
        !workers || workers > 32 || !limit || limit > 100000 || !pixels || pixels > 200000000 || dpi < 1)
        throw std::runtime_error("invalid PDFium input or limits");
    Session session{pool().acquire(workers)};
    auto& w = session.worker;
    auto& stats = pool().stats;
    try {
        const auto bytes = fs::file_size(pdf);
        auto probe = hooks.input ? hooks.input(false, bytes) : MemoryLease{};
        w.start(stats);
        w.begin(timeout);
        Open open{uint32_t(path.size()), limit};
        w.transfer(&open, sizeof(open), true);
        w.transfer(path.data(), path.size(), true);
        const int count = w.status();
        if (count == over_limit) throw std::runtime_error("PDF page count exceeds limit");
        if (count == password) throw std::runtime_error("PDF requires a password");
        if (count <= 0 || uint32_t(count) > limit) throw std::runtime_error("invalid PDF or page dimensions");
        std::vector<Size> sizes(count);
        w.transfer(sizes.data(), sizes.size()*sizeof(Size));
        if (hooks.page_count) hooks.page_count(count);
        probe = {};
        const int edge = int(std::sqrt(double(pixels)));
        for (int i = 0; i < count; ++i) {
            throw_if_cancelled();
            const auto [x, y] = sizes[i];
            if (!std::isfinite(x) || !std::isfinite(y) || x <= 0 || y <= 0)
                throw std::runtime_error("invalid PDF page dimensions");
            const double scale = std::min(dpi/72., double(edge)/std::max(x,y));
            const int width = std::clamp(int(std::ceil(x*scale)), 1, edge);
            const int height = std::clamp(int(std::ceil(y*scale)), 1, edge);
            auto lease = hooks.page ? hooks.page(width, height, true, bytes) : MemoryLease{};
            Image image{width, height, std::vector<uint8_t>(size_t(width)*height*3)};
            const auto start = Clock::now();
            w.request({uint32_t(i+1), uint32_t(width), uint32_t(height)}, timeout);
            w.transfer(image.rgb.data(), image.rgb.size());
            stats.render_us += std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count();
            ++stats.pages;
            if (i+1 == count) {
                w.request({}, timeout);
                if (++w.documents >= recycle) {
                    w.stop();
                    ++stats.recycled;
                }
                session.released = true;
                pool().release(w);
            }
            consume(i+1, std::move(image), std::move(lease));
        }
    } catch (const Worker::Timeout&) {
        ++stats.timeouts;
        throw;
    }
}
} // namespace omniocr
