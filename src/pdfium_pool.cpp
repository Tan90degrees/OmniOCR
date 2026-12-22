#include "heap_monitor.hpp"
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
#include <sys/mman.h>
#include <fcntl.h>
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
    std::atomic<uint64_t> shared{}, regions{}, adjusted{}, yields{}, starts{}, discarded{}, recycled{}, pages{}, timeouts{}, wait_us{}, render_us{};
};

class Worker {
    int fd_ = -1;
    pid_t pid_ = -1;
    Clock::time_point deadline_;
public:
    std::mutex snapshot_mutex;
    std::optional<heap::Stats> snapshot;
    int shared_fd=-1;
    unsigned documents = 0;
    bool busy = false;
    ~Worker() { stop(); }
    void stop() {
        if (shared_fd>=0) { close(shared_fd); shared_fd=-1; }
        if (fd_ < 0) return;
        close(fd_);
        fd_ = -1;
        kill(pid_, SIGKILL);
        while (waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
        documents = 0;
        std::lock_guard<std::mutex> lock(snapshot_mutex);
        snapshot.reset();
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
#ifdef MFD_CLOEXEC
        shared_fd=memfd_create("omniocr-page",MFD_CLOEXEC);
#endif
        posix_spawn_file_actions_t actions;
        int rc = posix_spawn_file_actions_init(&actions);
        if (!rc) {
            rc = posix_spawn_file_actions_adddup2(&actions, sockets[1], STDIN_FILENO);
            if (!rc && shared_fd>=0) rc=posix_spawn_file_actions_adddup2(&actions,shared_fd,3);
            char* args[] = {const_cast<char*>(path.c_str()), shared_fd>=0?const_cast<char*>("memfd"):nullptr, nullptr};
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
    bool render(Render r,int timeout,Image& image,bool shared) {
        const auto bytes=image.rgb.size();
        if (shared && shared_fd>=0 && !ftruncate(shared_fd,bytes)) r.shared=1;
        request(r,timeout);
        if (!r.shared) transfer(image.rgb.data(),bytes);
        else {
            size_t offset=0;
            while (offset<bytes) {
                throw_if_cancelled();
                auto n=pread(shared_fd,image.rgb.data()+offset,bytes-offset,offset);
                if (n<0 && errno==EINTR) continue;
                if (n<=0) throw std::runtime_error("PDFium shared frame read failed");
                offset+=size_t(n);
            }
            if (ftruncate(shared_fd,0)) throw std::runtime_error("PDFium shared frame release failed");
        }
        return r.shared;
    }
    void request(Render r, int timeout) {
        begin(timeout);
        r.pressure=heap_pressure.load();
        transfer(&r, sizeof(r), true);
        if (status() != ok) throw std::runtime_error("PDFium page rendering failed");
        if (!r.page) {
            heap::Stats value;
            transfer(&value,sizeof(value));
            std::lock_guard<std::mutex> lock(snapshot_mutex);
            snapshot=value;
        }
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
    Worker* try_region(size_t limit) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_>=limit || !waiting_.empty()) return nullptr;
        auto& w=*std::find_if(workers_.begin(),workers_.end(),[](auto& w){return !w.busy;});
        w.busy=true;
        peak_=std::max(peak_,++active_);
        return &w;
    }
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
        Json snapshots=Json::array();
        for (size_t i=0;i<workers_.size();++i) {
            auto& worker=workers_[i];
            std::lock_guard<std::mutex> guard(worker.snapshot_mutex);
            if (!worker.snapshot) continue;
            auto value=heap_metrics(*worker.snapshot);
            value["slot"]=i;
            snapshots.push_back(std::move(value));
        }
        return {{"worker_allocators",std::move(snapshots)},{"shared_frames",stats.shared.load()},{"region_renders",stats.regions.load()},
                {"adjusted_pages",stats.adjusted.load()},{"yields",stats.yields.load()},{"active", active_}, {"peak_active", peak_}, {"waiting", waiting_.size()},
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

std::optional<Image> render_region(const fs::path& pdf,const Json& settings,int n,
        int width,int height,std::array<int,4> rect,int factor) {
    // Never queue behind a reader: it may itself be waiting for this page.
    auto* slot=pool().try_region(settings.value("pdfium_workers",4u));
    if (!slot) return {};
    Session session{*slot};
    auto& w=*slot;
    auto& stats=pool().stats;
    auto path=pdf.string();
    const int timeout=settings.value("timeout_seconds",120);
    w.start(stats);
    w.begin(timeout);
    Open open{uint32_t(path.size()),settings.value("max_pages",1000u),uint32_t(n-1),0};
    w.transfer(&open,sizeof(open),true);
    w.transfer(path.data(),path.size(),true);
    if (w.status()<n) throw std::runtime_error("cannot reopen PDF for region");
    const auto [x,y,r,b]=rect;
    const int rw=(r-x)*factor,rh=(b-y)*factor;
    Image image{rw,rh,image_cache().take(size_t(rw)*rh*3)};
    Render request{uint32_t(n),uint32_t(rw),uint32_t(rh),uint32_t(width*factor),
                   uint32_t(height*factor),uint32_t(x*factor),uint32_t(y*factor)};
    if (w.render(request,timeout,image,settings.value("shared_frames",false))) ++stats.shared;
    ++stats.regions;
    w.request({},timeout);
    if (++w.documents>=settings.value("pdfium_max_documents",256u)) { w.stop(); ++stats.recycled; }
    session.released=true;
    pool().release(w);
    return image;
}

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
        const auto adaptive=settings.value("adaptive_render",Json::object());
        const bool shared=settings.value("shared_frames",false);
        Open open{uint32_t(path.size()),limit,uint32_t(hooks.start),hooks.yield?16u:limit};
        w.transfer(&open, sizeof(open), true);
        w.transfer(path.data(), path.size(), true);
        const int count = w.status();
        if (count == over_limit) throw std::runtime_error("PDF page count exceeds limit");
        if (count == password) throw std::runtime_error("PDF requires a password");
        if (count <= 0 || uint32_t(count) > limit) throw std::runtime_error("invalid PDF or page dimensions");
        if (count<=hooks.start) throw std::runtime_error("PDF changed while reading");
        std::vector<Size> sizes(std::min(open.span,uint32_t(count-hooks.start)));
        w.transfer(sizes.data(), sizes.size()*sizeof(Size));
        if (hooks.page_count) hooks.page_count(count);
        probe = {};
        const int edge = int(std::sqrt(double(pixels)));
        for (int i = hooks.start; i < count; ++i) {
            throw_if_cancelled();
            const auto [x, y] = sizes[i-hooks.start];
            if (!std::isfinite(x) || !std::isfinite(y) || x <= 0 || y <= 0)
                throw std::runtime_error("invalid PDF page dimensions");
            double selected=dpi;
            if (adaptive.value("enabled",false)) {
                Render inspect{uint32_t(i+1),1,1};
                inspect.inspect=1;
                w.request(inspect,timeout);
                Content c;
                w.transfer(&c,sizeof(c));
                const double target=72.*adaptive.value("min_long_edge",1600)/std::max(x,y);
                const int upper=adaptive.value("max_dpi",std::max(240,dpi));
                if (c.vector) {
                    selected=std::max(selected,target);
                    if (c.min_font>0 && c.min_font<8) selected=std::max(selected,180.);
                } else if (c.scan_dpi>0) {
                    selected=std::min(std::max(selected,target),
                        std::max(double(adaptive.value("min_dpi",std::min(96,dpi))),double(c.scan_dpi)));
                }
                selected=std::min(selected,double(upper));
                if (selected!=dpi) ++stats.adjusted;
            }
            const double scale = std::min(selected/72., double(edge)/std::max(x,y));
            const int width = std::clamp(int(std::ceil(x*scale)), 1, edge);
            const int height = std::clamp(int(std::ceil(y*scale)), 1, edge);
            auto lease = hooks.page ? hooks.page(width, height, true, bytes) : MemoryLease{};
            Image image{width, height, image_cache().take(size_t(width)*height*3)};
            const auto start = Clock::now();
            if (w.render({uint32_t(i+1), uint32_t(width), uint32_t(height)},timeout,image,shared))
                ++stats.shared;
            stats.render_us += std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count();
            ++stats.pages;
            const bool last=i+1==count;
            if (!last) consume(i+1,std::move(image),std::move(lease));
            const bool stop=!last && hooks.yield && hooks.yield(i+1,i+1-hooks.start==int(sizes.size()));
            if (last || stop) {
                w.request({}, timeout);
                if (++w.documents >= recycle) {
                    w.stop();
                    ++stats.recycled;
                }
                session.released = true;
                pool().release(w);
            }
            if (stop) { ++stats.yields; return; }
            if (last) consume(i+1,std::move(image),std::move(lease));
        }
    } catch (const Worker::Timeout&) {
        ++stats.timeouts;
        throw;
    }
}
} // namespace omniocr
