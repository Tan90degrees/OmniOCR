#include "heap_monitor.hpp"
#include "head_capture.hpp"
#include "allocator.hpp"
#include "page_spool.hpp"
#include "omniocr/core.hpp"
#include "box_pool.hpp"
#include "document_reader.hpp"
#include "resource_gate.hpp"
#include "cgroup_memory.hpp"
#include <microhttpd.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdlib>
#include <deque>
#include <queue>
#include <fcntl.h>
#include <unistd.h>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <limits>
#include <numeric>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <sys/stat.h>
#include <sys/resource.h>
#include <arpa/inet.h>
#include <cctype>
#include <iterator>

namespace omniocr {
namespace {
struct Options {
    fs::path config, data_dir, allowed_root;
    std::string host = "127.0.0.1", api_key;
    bool allow_head = true;
    unsigned short port = 8080;
    size_t max_upload_bytes = 64 * 1024 * 1024, max_jobs = 1000;
    size_t max_active_jobs = 64, max_inflight_upload_bytes = 256 * 1024 * 1024;
    size_t max_queued_page_bytes = 256 * 1024 * 1024;
    size_t max_result_bytes = 64 * 1024 * 1024, max_asset_bytes = 128 * 1024 * 1024;
    int page_workers = 4, box_workers = 1, document_workers = 2, max_queued_pages = 2;
    unsigned http_connections = 128, connection_timeout_seconds = 30;
};
bool below(const fs::path& root, const fs::path& path) {
    auto a = root.begin(), b = path.begin();
    for (; a != root.end() && b != path.end(); ++a, ++b)
        if (*a != *b) return false;
    return a == root.end();
}
std::string new_id() {
    // Opaque job identifiers, not an authorization mechanism.
    std::random_device random;
    std::ostringstream stream;
    for (int i = 0; i < 4; ++i)
        stream << std::hex << std::setfill('0') << std::setw(8) << uint32_t(random());
    return stream.str();
}
int number(const Json& item, const char* key, int fallback, int lower, int upper) {
    if (!item.contains(key)) return fallback;
    const auto& value = item.at(key);
    if (!value.is_number_integer() && !value.is_number_unsigned())
        throw std::runtime_error(std::string(key) + " must be an integer");
    if (value.is_number_unsigned()) {
        const uint64_t n = value.get<uint64_t>();
        if (n < uint64_t(std::max(0, lower)) || n > uint64_t(upper))
            throw std::runtime_error(std::string(key) + " out of range");
        return int(n);
    }
    const int64_t n = value.get<int64_t>();
    if (n < lower || n > upper) throw std::runtime_error(std::string(key) + " out of range");
    return int(n);
}
std::string extension(const std::string& input) {
    std::string ext = input;
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    if (!supports_input_extension(ext))
        throw std::runtime_error("unsupported upload extension");
    return ext;
}
MHD_Result respond(MHD_Connection* connection, unsigned status, const std::string& body,
                   const char* type = "application/json; charset=utf-8",
                   const char* retry_after = nullptr) {
    auto* response = MHD_create_response_from_buffer(body.size(), const_cast<char*>(body.data()),
                                                      MHD_RESPMEM_MUST_COPY);
    if (!response) return MHD_NO;
    if (status != MHD_HTTP_NO_CONTENT)
        MHD_add_response_header(response, MHD_HTTP_HEADER_CONTENT_TYPE, type);
    MHD_add_response_header(response, "Cache-Control", "no-store");
    if (retry_after) MHD_add_response_header(response, "Retry-After", retry_after);
    const auto result = MHD_queue_response(connection, status, response);
    MHD_destroy_response(response);
    return result;
}
// File-backed responses avoid reading and then copying the entire output for
// each downloader. MHD owns the fd after successful response construction.
MHD_Result respond_file(MHD_Connection* connection, const fs::path& path,
                        uint64_t limit, const char* type) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) throw std::runtime_error("cannot open result");
    struct stat info{};
    if (::fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) || info.st_size < 0 ||
        uint64_t(info.st_size) > limit) {
        ::close(fd);
        throw std::runtime_error("result is missing or exceeds response limit");
    }
    // Open nonblocking to reject special files without hanging, then provide
    // the blocking regular descriptor required by libmicrohttpd.
    const int flags = ::fcntl(fd, F_GETFL);
    if (flags < 0 || ::fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0) {
        ::close(fd);
        throw std::runtime_error("cannot prepare result file");
    }
    auto* response = MHD_create_response_from_fd64(uint64_t(info.st_size), fd);
    if (!response) { ::close(fd); return MHD_NO; }
    MHD_add_response_header(response, MHD_HTTP_HEADER_CONTENT_TYPE, type);
    MHD_add_response_header(response, "Cache-Control", "no-store");
    const auto result = MHD_queue_response(connection, MHD_HTTP_OK, response);
    MHD_destroy_response(response);
    return result;
}
MHD_Result failure(MHD_Connection* conn, unsigned code, const std::string& error) {
    return respond(conn, code, Json{{"error", error}}.dump());
}
struct CapacityError : std::runtime_error {
    unsigned status;
    CapacityError(unsigned code, const char* message) : std::runtime_error(message), status(code) {}
};
MHD_Result capacity_failure(MHD_Connection* conn, const CapacityError& error) {
    return respond(conn, error.status, Json{{"error", error.what()}}.dump(),
                   "application/json; charset=utf-8",
                   error.status == MHD_HTTP_TOO_MANY_REQUESTS ? "1" : nullptr);
}
volatile std::sig_atomic_t stopping = 0;
extern "C" void stop_server(int) { stopping = 1; }
} // namespace

class ServerScheduler {
    struct PageResult {
        MemoryLease budget;
        Page page;
    };
    struct FinishedDocument {
        std::vector<MemoryLease> retained;
        Document doc;
    };
    using LeaseClock = std::chrono::steady_clock;
    struct Job {
        LeaseClock::time_point deadline{};
        bool expired = false;
        std::string id;
        fs::path input, output;
        std::string state = "queued", error;
        CancellationToken cancel = std::make_shared<std::atomic<bool>>(false);
        bool uploaded = false, reader_running = false, finalizer_running = false;
        bool cleanup_queued = false, deleting = false, failure_draining = false;
        size_t pages_running = 0;
        int priority = 0, pages_completed = 0, pages_queued = 0;
        uint64_t sequence = 0, turn = 0;
        size_t upload_bytes = 0;
        bool reader_done = false;
        size_t outstanding = 0;
        std::map<int, PageResult> pages;
        std::shared_ptr<memory::File> memory;
        std::string source;
        std::unique_ptr<HeadCapture> head;
        std::shared_ptr<PageSpool> spool;
        uint64_t largest_spool=0;
        int resume_page=0;
        bool queued_reader=false;
    };
    struct JobPriority {
        bool operator()(const std::shared_ptr<Job>& a, const std::shared_ptr<Job>& b) const {
            if (a->priority != b->priority) return a->priority < b->priority;
            return a->turn > b->turn;
        }
    };
    struct Pending {
        std::shared_ptr<Job> job;
        int number;
        uint64_t sequence;
        MemoryLease memory;
        Image image;
    };
    HeapMonitor heap_monitor_;
    Pipeline pipeline_;
    Json document_settings_;
    Json postprocess_settings_;
    int schema_version_ = 0;
    Options options_;
    Json memory_settings_;
    bool stream_=false, fair_=false;
    // Outlives all queued pages and retained results.
    std::unique_ptr<memory::Budget> memory_;
    BoxTaskPool box_pool_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::map<std::string, std::shared_ptr<Job>> jobs_;
    std::set<std::string> reservations_;
    size_t active_jobs_ = 0, draining_failed_jobs_ = 0, inflight_upload_bytes_ = 0;
    uint64_t admitted_ = 0, succeeded_ = 0, failed_ = 0, cancelled_ = 0, rejected_ = 0;
    // Completed jobs remain queryable, but never participate in scheduling.
    std::priority_queue<std::shared_ptr<Job>, std::vector<std::shared_ptr<Job>>, JobPriority> waiting_;
    std::deque<Pending> pages_;
    size_t queued_page_bytes_ = 0;
    std::unique_ptr<ResourceGate> admission_;
    std::thread admission_thread_;
    std::condition_variable admission_changed_;
    std::vector<std::thread> threads_;
    std::thread cleanup_thread_;
    int lease_seconds_ = 0;
    bool renew_on_poll_ = true, cancel_on_expire_ = true;
    uint64_t renewed_ = 0, expired_ = 0;
    std::condition_variable lease_changed_;
    // One deadline per active job. Repeated polls do not accumulate stale timers.
    std::set<std::pair<LeaseClock::time_point, std::string>> deadlines_;
    std::deque<std::shared_ptr<Job>> cleanup_queue_;
    bool cleanup_shutdown_ = false;
    uint64_t sequence_ = 0;
    bool shutdown_ = false;

    static bool terminal(const std::string& state) {
        return state == "succeeded" || state == "failed" || state == "cancelled";
    }
    size_t admission_inflight_locked() const {
        return active_jobs_ + reservations_.size() + draining_failed_jobs_;
    }
    void admission_update_locked() {
        if (admission_) admission_->active(admission_inflight_locked());
    }
    void finish_failed_drain_locked(const std::shared_ptr<Job>& job) {
        if (!job->failure_draining || job->reader_running || job->pages_running || job->finalizer_running) return;
        job->failure_draining = false;
        --draining_failed_jobs_;
        admission_update_locked();
    }
    void govern_admission(const CgroupMemory& cgroup, const fs::path& dir) {
        const auto interval = std::chrono::milliseconds(admission_->sample_interval_ms());
        std::unique_lock<std::mutex> lock(mutex_);
        auto previous=cpu_seconds(dir);
        auto last=std::chrono::steady_clock::now();
        while (!admission_changed_.wait_for(lock, interval, [&] { return shutdown_; })) {
            lock.unlock();
            const auto [used, limit] = cgroup.sample();
            auto current=cpu_seconds(dir);
            auto now=std::chrono::steady_clock::now();
            double cores=current>=previous && previous>=0 ?
                (current-previous)/std::chrono::duration<double>(now-last).count() : -1;
            last=now;
            previous=current;
            const auto [overloads, waiting] = memory_ ? memory_->pressure() : std::pair<uint64_t, bool>{};
            lock.lock();
            if (shutdown_) return;
            admission_->sample(used, limit, overloads, waiting, cores);
            changed_.notify_all();
        }
    }
    void disarm_locked(Job& job) {
        if (job.deadline == LeaseClock::time_point{}) return;
        deadlines_.erase({job.deadline, job.id});
        job.deadline = {};
    }
    void arm_locked(Job& job) {
        disarm_locked(job);
        job.deadline = LeaseClock::now() + std::chrono::seconds(lease_seconds_);
        // Compare after insertion: begin() must not be evaluated on the old set.
        const auto inserted = deadlines_.emplace(job.deadline, job.id).first;
        if (inserted == deadlines_.begin())
            lease_changed_.notify_one();
    }
    void cancel_locked(const std::shared_ptr<Job>& job, const char* reason) {
        disarm_locked(*job);
        job->cancel->store(true, std::memory_order_relaxed);
        job->state = "cancelling";
        job->error = reason;
        job->pages.clear();
        discard_pages_locked(job);
        decltype(waiting_) retained;
        while (!waiting_.empty()) {
            auto next = waiting_.top(); waiting_.pop();
            if (next != job) retained.push(std::move(next));
        }
        waiting_.swap(retained);
        finish_cancel_locked(job);
        changed_.notify_all();
    }
    // A poll racing the timer cannot revive an already expired lease.
    void expire_locked(const std::shared_ptr<Job>& job) {
        if (job->deadline == LeaseClock::time_point{} || LeaseClock::now() < job->deadline) return;
        disarm_locked(*job);
        job->expired = true;
        ++expired_;
        if (cancel_on_expire_) cancel_locked(job, "job lease expired");
    }
    void lease_worker() {
        std::unique_lock<std::mutex> lock(mutex_);
        while (!shutdown_) {
            if (deadlines_.empty()) {
                lease_changed_.wait(lock);
                continue;
            }
            const auto deadline = deadlines_.begin()->first;
            if (deadline > LeaseClock::now()) {
                lease_changed_.wait_until(lock, deadline);
                continue;
            }
            expire_locked(jobs_.at(deadlines_.begin()->second));
        }
    }
    Json lease_info() const {
        return {{"timeout_seconds", lease_seconds_}, {"renew_on_poll", renew_on_poll_},
                {"cancel_on_expire", cancel_on_expire_}};
    }
    Json status_locked(const Job& j) const {
        Json result = {{"id", j.id}, {"status", j.state}, {"priority", j.priority},
                {"pages_queued", j.pages_queued}, {"pages_completed", j.pages_completed},
                {"error", j.error}, {"source_name", j.input.filename().string()},
                {"source_type", j.uploaded ? "upload" : "path"},
                {"source_bytes", j.uploaded ? j.upload_bytes : 0},
                {"result_url", "/v1/jobs/" + j.id + "/result"},
                {"markdown_url", "/v1/jobs/" + j.id + "/result?format=markdown"}};
        if (j.head) {
            result["head"] = true;
            result["pipeline"] = pipeline_.config_.contains("page_model") ? "single_stage" : "two_stage";
            result["head_omitted"] = j.head->omitted.load();
        }
        if (lease_seconds_) {
            auto lease = lease_info();
            lease["expired"] = j.expired;
            lease["remaining_ms"] = std::max<int64_t>(0, std::chrono::duration_cast<std::chrono::milliseconds>(
                j.deadline - LeaseClock::now()).count());
            result["job_lease"] = std::move(lease);
        }
        if (j.memory) result["memory_budget"] = memory_->metrics(j.memory.get());
        return result;
    }
    bool finish_cancel_locked(const std::shared_ptr<Job>& job) {
        finish_failed_drain_locked(job);
        if (job->state=="failed" && !job->reader_running && !job->pages_running && !job->finalizer_running)
            job->spool.reset();
        if (job->state != "cancelling" || job->reader_running || job->pages_running ||
            job->finalizer_running || job->cleanup_queued)
            return false;
        job->pages.clear();
        job->cleanup_queued = true;
        cleanup_queue_.push_back(job);
        changed_.notify_all();
        return true;
    }
    void cleanup_worker() {
        while (true) {
            std::shared_ptr<Job> job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                changed_.wait(lock, [&] { return cleanup_shutdown_ || !cleanup_queue_.empty(); });
                if (cleanup_shutdown_ && cleanup_queue_.empty()) return;
                job = std::move(cleanup_queue_.front());
                cleanup_queue_.pop_front();
            }
            std::error_code error;
            job->spool.reset();
            fs::remove_all(job->output, error);
            {
                std::lock_guard<std::mutex> guard(mutex_);
                if (error) job->error += "; output cleanup failed: " + error.message();
                job->state = "cancelled";
                ++cancelled_;
                --active_jobs_;
                admission_update_locked();
                inflight_upload_bytes_ -= job->upload_bytes;
            }
            changed_.notify_all();
        }
    }
    void discard_pages_locked(const std::shared_ptr<Job>& job) {
        // Destroy image storage before the matching lease even when deque
        // erasure moves other entries over this one.
        for (auto& pending : pages_) {
            if (pending.job != job) continue;
            queued_page_bytes_ -= pending.image.rgb.size();
            pending.image = {};
            pending.memory = {};
        }
        pages_.erase(std::remove_if(pages_.begin(), pages_.end(),
            [&](const Pending& pending) { return pending.job == job; }), pages_.end());
    }

    void fail_locked(const std::shared_ptr<Job>& job, const std::string& message) {
        if (terminal(job->state) || job->state == "cancelling") return;
        disarm_locked(*job);
        job->state = "failed";
        job->cancel->store(true, std::memory_order_relaxed);
        ++failed_;
        --active_jobs_;
        if (admission_ && (job->reader_running || job->pages_running || job->finalizer_running)) {
            job->failure_draining = true;
            ++draining_failed_jobs_;
        }
        admission_update_locked();
        inflight_upload_bytes_ -= job->upload_bytes;
        job->error = message;
        job->pages.clear();
        discard_pages_locked(job);
        changed_.notify_all();
    }
    bool finalize_locked(const std::shared_ptr<Job>& job, FinishedDocument& output) {
        if (!job->reader_done || job->outstanding || job->state == "failed" ||
            job->state == "cancelling" || terminal(job->state) ||
            job->state == "finalizing") return false;
        if (!job->pages_completed) {
            fail_locked(job, "document produced no pages");
            return false;
        }
        output.doc.source = job->source;
        output.doc.pages.reserve(job->pages.size());
        output.retained.reserve(job->pages.size());
        for (auto& entry : job->pages) {
            output.retained.push_back(std::move(entry.second.budget));
            output.doc.pages.push_back(std::move(entry.second.page));
        }
        job->state = "finalizing";
        job->finalizer_running = true;
        job->pages.clear();
        return true;
    }
    void finalize(const std::shared_ptr<Job>& job, FinishedDocument output) {
        CancellationScope scope(job->cancel.get());
        MemoryLease workspace;
        try {
            // Reserve a separate pool so a full result pool cannot prevent
            // finalization and reclamation of retained pages.
            if (job->spool) {
                const auto cap=memory_settings_.value("finalize_bytes",1024*memory::MiB);
                const auto bytes=std::max<uint64_t>(65536,memory::mul(job->largest_spool,10));
                const bool merge=postprocess_settings_.value("cross_page_tables",Json::object()).value("enabled",false);
                const auto needed=merge ? std::max(bytes,cap) : bytes;
                if (memory_) workspace=memory_->acquire(job->memory,memory::finalize,needed);
                job->spool->finish(job->pages_completed,job->source,postprocess_settings_,job->head ? 2 : schema_version_,
                                   memory_?needed:UINT64_MAX);
                job->spool.reset();
            } else {
                workspace = memory_ ? memory_->acquire(job->memory, memory::finalize,
                    memory::add(64 * 1024, memory::mul(memory_->retained(*job->memory), 10))) : MemoryLease{};
                postprocess_document(output.doc, postprocess_settings_);
                write_outputs(output.doc, job->output, "both", job->head ? 2 : schema_version_);
            }
            output.doc = {};
            output.retained.clear();
            workspace = {};
            std::lock_guard<std::mutex> guard(mutex_);
            expire_locked(job);
            job->finalizer_running = false;
            if (job->state == "finalizing") {
                disarm_locked(*job);
                job->state = "succeeded";
                ++succeeded_;
                --active_jobs_;
                admission_update_locked();
                inflight_upload_bytes_ -= job->upload_bytes;
            } else finish_cancel_locked(job);
        } catch (const std::exception& e) {
            output.doc = {};
            output.retained.clear();
            workspace = {};
            std::lock_guard<std::mutex> guard(mutex_);
            job->finalizer_running = false;
            fail_locked(job, e.what());
            finish_cancel_locked(job);
        }
        changed_.notify_all();
    }
    size_t page_window_locked() const {
        if (admission_ && admission_->constrained()) return 1;
        const auto share=std::max<size_t>(1,options_.page_workers/std::max<size_t>(1,active_jobs_));
        return memory_ ? std::min(share,memory_settings_.value("max_pages_per_file",size_t(2))) : share;
    }
    void reader() {
        while (true) {
            std::shared_ptr<Job> job;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                changed_.wait(lock, [&] {
                    if (shutdown_) return true;
                    decltype(waiting_) blocked;
                    while (!waiting_.empty()) {
                        auto next=waiting_.top();
                        waiting_.pop();
                        if (next->cancel->load()) continue;
                        if (!next->queued_reader || next->outstanding<page_window_locked()) {
                            job=next;
                            break;
                        }
                        blocked.push(next);
                    }
                    while (!blocked.empty()) { waiting_.push(blocked.top()); blocked.pop(); }
                    return bool(job);
                });
                if (shutdown_) return;
                if (job->state != "queued" && !job->queued_reader) continue;
                job->queued_reader=false;
                job->state = "reading";
                job->reader_running = true;
            }
            CancellationScope scope(job->cancel.get());
            try {
                DocumentReadHooks hooks;
                bool yielded=false;
                if (fair_ && (job->input.extension()==".pdf" || job->input.extension()==".PDF")) {
                    hooks.start=job->resume_page;
                    hooks.yield=[&](int n,bool end) {
                        std::lock_guard<std::mutex> guard(mutex_);
                        if (shutdown_ || job->cancel->load()) throw std::runtime_error("read cancelled");
                        if (!end && waiting_.empty() && job->outstanding<page_window_locked()) return false;
                        job->resume_page=n;
                        yielded=true;
                        return true;
                    };
                }
                if (memory_) {
                    using namespace memory;
                    const auto source = fs::file_size(job->input);
                    auto ext = job->input.extension().string();
                    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
                    const auto expanded = (ext == ".docx" || ext == ".pptx" || ext == ".xlsx" ||
                        ext == ".odt" || ext == ".ods" || ext == ".odp" || ext == ".epub" || ext == ".ofd") ?
                        zip_declared_expanded_bytes(job->input, source) : 0;
                    memory_->set_source(*job->memory, source, expanded);
                    const auto conversion_bytes = add(memory_settings_.value("conversion_base_bytes", 128 * MiB),
                        mul(std::max(source, expanded), memory_settings_.value("conversion_expansion_multiplier", uint64_t(6))));
                    const auto pdf_base = memory_settings_.value("pdf_base_bytes", 32 * MiB);
                    hooks.input = [&, conversion_bytes, pdf_base](bool converting, uint64_t bytes) {
                        return memory_->acquire(job->memory, input, converting ? conversion_bytes : add(pdf_base, mul(bytes, 2)));
                    };
                    hooks.page_count = [&](int count) { memory_->set_page_count(*job->memory, count); };
                    hooks.decoded_page_bytes = [this](int w, int h) { return pipeline_.estimated_page_resident_bytes(w, h); };
                    hooks.decode_workspace_bytes = [](int w, int h) { return add(64 * 1024, mul(uint64_t(w) * h, 16)); };
                    hooks.page = [&, pdf_base](int w, int h, bool pdf, uint64_t encoded) {
                        const auto decode = add(hooks.decode_workspace_bytes(w, h), encoded);
                        const auto render = pdf ? add(add(pdf_base, mul(encoded, 2)), mul(uint64_t(w) * h, 12)) : 0;
                        return memory_->acquire(job->memory, page, std::max({decode, render, hooks.decoded_page_bytes(w, h)}));
                    };
                }
                read_document_owned(job->input, document_settings_, [&](int number, Image&& image, MemoryLease lease) {
                    Image owned = std::move(image);
                    throw_if_cancelled();
                    const size_t bytes = owned.rgb.size();
                    if (bytes > options_.max_queued_page_bytes)
                        throw std::runtime_error("rendered page exceeds queued page byte limit");
                    std::unique_lock<std::mutex> lock(mutex_);
                    changed_.wait(lock, [&] {
                        return shutdown_ || job->state == "failed" || job->state == "cancelling" ||
                               (pages_.size() < size_t(options_.max_queued_pages) &&
                                bytes <= options_.max_queued_page_bytes - queued_page_bytes_);
                    });
                    if (shutdown_ || job->state == "failed" || job->state == "cancelling")
                        throw std::runtime_error("document processing cancelled");
                    pages_.push_back({job, number, sequence_++, std::move(lease), std::move(owned)});
                    queued_page_bytes_ += bytes;
                    ++job->outstanding;
                    ++job->pages_queued;
                    job->state = "processing";
                    lock.unlock();
                    changed_.notify_all();
                }, hooks);
                FinishedDocument done;
                bool ready;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (yielded && !job->cancel->load()) {
                        job->turn=sequence_++;
                        waiting_.push(job);
                        job->queued_reader=true;
                        job->reader_running=false;
                        changed_.notify_all();
                        continue;
                    }
                    job->reader_done = true;
                    job->reader_running = false;
                    ready = finalize_locked(job, done);
                    finish_cancel_locked(job);
                }
                if (ready) finalize(job, std::move(done));
            } catch (const std::exception& e) {
                std::lock_guard<std::mutex> lock(mutex_);
                job->reader_running = false;
                fail_locked(job, e.what());
                finish_cancel_locked(job);
            } catch (...) {
                std::lock_guard<std::mutex> lock(mutex_);
                job->reader_running = false;
                fail_locked(job, "unknown document reader error");
                finish_cancel_locked(job);
            }
        }
    }
    void page_worker() {
        while (true) {
            Pending work;
            {
                std::unique_lock<std::mutex> lock(mutex_);
                changed_.wait(lock, [&] { return shutdown_ || !pages_.empty(); });
                if (shutdown_) return;
                auto chosen = std::max_element(pages_.begin(), pages_.end(),
                    [](const Pending& a, const Pending& b) {
                        if (a.job->priority != b.job->priority)
                            return a.job->priority < b.job->priority;
                        return a.sequence > b.sequence;
                    });
                work = std::move(*chosen);
                pages_.erase(chosen);
                queued_page_bytes_ -= work.image.rgb.size();
                ++work.job->pages_running;
            }
            changed_.notify_all();
            std::shared_ptr<MemoryLease> retained;
            auto release=[&] {
                image_cache().recycle(std::move(work.image.rgb));
                work.image={};
                work.memory={};
            };
            try {
                CancellationScope scope(work.job->cancel.get());
                retained=std::make_shared<MemoryLease>();
                if (memory_) *retained=memory_->acquire(work.job->memory,memory::result,0);
                Pipeline::BoxSubmit submit;
                if (options_.box_workers>1)
                    submit=[this](std::function<void()> task){return box_pool_.submit(std::move(task));};
                Pipeline::PageDone done;
                if (pipeline_.recognition_pool_ && !pipeline_.config_.contains("page_model"))
                    done=[this,job=work.job,n=work.number,retained](Page page,std::exception_ptr error) {
                        finish_page(job,n,std::move(*retained),std::move(page),error);
                    };
                auto page=pipeline_.process_page(work.number,work.image,work.job->output,options_.box_workers,
                    submit,work.job->cancel,&work.memory,retained.get(),work.job->input,work.job->head.get(),
                    done,release);
                if (!done) {
                    release();
                    finish_page(work.job,work.number,std::move(*retained),std::move(page),{});
                }
            } catch (...) {
                release();
                finish_page(work.job,work.number,retained ? std::move(*retained) : MemoryLease{},
                            {},std::current_exception());
            }
        }
    }
    void finish_page(const std::shared_ptr<Job>& job,int number,MemoryLease retained,
                     Page page,std::exception_ptr error) {
            bool counted=true;
            try {
                CancellationScope scope(job->cancel.get());
                if (error) std::rethrow_exception(error);
                uint64_t spooled=0;
                if (job->spool) {
                    auto scratch = memory_ ? memory_->acquire(job->memory,memory::finalize,
                        memory::add(65536,memory::mul(retained.bytes(),6))) : MemoryLease{};
                    spooled=job->spool->write(page);
                    page={};
                    retained={};
                }
                FinishedDocument done;
                bool ready;
                {
                    std::lock_guard<std::mutex> guard(mutex_);
                    --job->pages_running;
                    counted = false;
                    ready = false;
                    if (job->state != "cancelling" && !terminal(job->state)) {
                        if (spooled) job->largest_spool=std::max(job->largest_spool,spooled);
                        else if (!job->pages.emplace(number, PageResult{std::move(retained), std::move(page)}).second)
                            throw std::runtime_error("duplicate PDF page number");
                        ++job->pages_completed;
                        --job->outstanding;
                        ready = finalize_locked(job, done);
                    } else {
                        page = {};
                        retained = {};
                    }
                    finish_cancel_locked(job);
                }
                changed_.notify_all();
                if (ready) finalize(job, std::move(done));
            } catch (const std::exception& e) {
                std::lock_guard<std::mutex> guard(mutex_);
                if (counted) --job->pages_running;
                fail_locked(job, e.what());
                finish_cancel_locked(job);
            } catch (...) {
                std::lock_guard<std::mutex> guard(mutex_);
                if (counted) --job->pages_running;
                fail_locked(job, "unknown page inference error");
                finish_cancel_locked(job);
            }
    }
public:
    explicit ServerScheduler(Json config, Options options)
        : heap_monitor_(config.value("server",Json::object()).value("allocator",Json::object())),
          pipeline_(config), document_settings_(config.value("document", Json::object())),
          postprocess_settings_(config.value("postprocess",Json::object())),
          schema_version_(config.value("output",Json::object()).value("schema_version",0)),
          options_(std::move(options)),
          memory_settings_(config.value("server", Json::object()).value("memory_budget", Json::object())),
          memory_(memory_settings_.value("enabled", false) ? std::make_unique<memory::Budget>(memory_settings_) : nullptr),
          box_pool_(options_.box_workers > 1 ? options_.box_workers : 0) {
        fs::create_directories(options_.data_dir / "jobs");
        fs::permissions(options_.data_dir / "jobs", fs::perms::owner_all,
                        fs::perm_options::replace);
        try {
            const auto server = config.value("server", Json::object());
            const auto lease = server.value("job_lease", Json::object());
            if (lease.value("enabled", false)) {
                lease_seconds_ = lease.value("timeout_seconds", 60);
                renew_on_poll_ = lease.value("renew_on_poll", true);
                cancel_on_expire_ = lease.value("cancel_on_expire", true);
                threads_.emplace_back([this] { lease_worker(); });
            }
            stream_=server.value("stream_results",false);
            fair_=server.value("fair_pages",false);
            const auto settings = server.value("resource_admission",server.value("admission_aimd", Json::object()));
            threads_.emplace_back([this, cgroup=CgroupMemory(settings.value("cgroup_memory_path",std::string{}))] {
                std::unique_lock<std::mutex> lock(mutex_);
                while (!shutdown_) {
                    lock.unlock();
                    heap_monitor_.sample(cgroup.sample());
                    lock.lock();
                    admission_changed_.wait_for(lock,std::chrono::seconds(1),[&]{return shutdown_;});
                }
            });
            if (settings.value("enabled",false)) {
                const auto dir=settings.value("cgroup_memory_path", std::string{});
                CgroupMemory cgroup(dir);
                const auto [used, limit] = cgroup.sample();
                admission_ = std::make_unique<ResourceGate>(settings, options_.max_active_jobs);
                admission_->sample(used, limit);
                admission_thread_ = std::thread([this, dir, cgroup = std::move(cgroup)] {
                    govern_admission(cgroup,dir.empty()?"/sys/fs/cgroup":dir);
                });
            }
            for (int i = 0; i < options_.page_workers; ++i)
                threads_.emplace_back([this] { page_worker(); });
            for (int i = 0; i < options_.document_workers; ++i)
                threads_.emplace_back([this] { reader(); });
            cleanup_thread_ = std::thread([this] { cleanup_worker(); });
        } catch (...) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                shutdown_ = true;
                cleanup_shutdown_ = true;
            }
            changed_.notify_all();
            lease_changed_.notify_one();
            admission_changed_.notify_all();
            if (admission_thread_.joinable()) admission_thread_.join();
            for (auto& thread : threads_) thread.join();
            if (cleanup_thread_.joinable()) cleanup_thread_.join();
            throw;
        }
    }
    ~ServerScheduler() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            shutdown_ = true;
            for (auto& entry : jobs_) entry.second->cancel->store(true, std::memory_order_relaxed);
        }
        changed_.notify_all();
        lease_changed_.notify_one();
        admission_changed_.notify_all();
        if (admission_thread_.joinable()) admission_thread_.join();
        for (auto& worker : threads_) worker.join();
        pipeline_.drain_recognition();
        { std::lock_guard<std::mutex> guard(mutex_); cleanup_shutdown_ = true; }
        changed_.notify_all();
        if (cleanup_thread_.joinable()) cleanup_thread_.join();
    }
    fs::path staging(const std::string& id) {
        const auto dir = options_.data_dir / "jobs" / id;
        if (!fs::create_directory(dir)) throw std::runtime_error("job storage collision");
        fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace);
        return dir;
    }
    std::string reserve() {
        std::lock_guard<std::mutex> guard(mutex_);
        if (admitted_ + reservations_.size() >= options_.max_jobs) {
            ++rejected_;
            throw CapacityError(MHD_HTTP_SERVICE_UNAVAILABLE, "cumulative job limit reached");
        }
        if (!admission_ && active_jobs_ + reservations_.size() >= options_.max_active_jobs) {
            ++rejected_;
            throw CapacityError(MHD_HTTP_TOO_MANY_REQUESTS, "active job limit reached");
        }
        if (admission_ && (admission_->critical() || admission_inflight_locked() >= admission_->limit())) {
            ++rejected_;
            const bool critical = admission_->critical();
            admission_->rejection(critical);
            throw CapacityError(MHD_HTTP_TOO_MANY_REQUESTS,
                critical ? "container memory pressure" : "adaptive active job limit reached");
        }
        for (int tries = 0; tries < 10; ++tries) {
            std::string id = new_id();
            if (!jobs_.count(id) && !reservations_.count(id) &&
                !fs::exists(options_.data_dir / "jobs" / id)) {
                reservations_.insert(id);
                admission_update_locked();
                return id;
            }
        }
        throw std::runtime_error("cannot allocate a unique job ID");
    }
    void release_reservation(const std::string& id, size_t upload_bytes) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (reservations_.erase(id)) {
            inflight_upload_bytes_ -= upload_bytes;
            admission_update_locked();
        }
    }
    bool charge_upload(size_t bytes) {
        std::lock_guard<std::mutex> guard(mutex_);
        if (bytes > options_.max_inflight_upload_bytes - inflight_upload_bytes_) {
            ++rejected_;
            return false;
        }
        inflight_upload_bytes_ += bytes;
        return true;
    }
    void submit(const std::string& id, const fs::path& input, int priority,
                size_t upload_bytes = 0, bool uploaded = false, bool head = false) {
        auto job = std::make_shared<Job>();
        job->id = id; job->input = input;
        if (head) job->head = std::make_unique<HeadCapture>(options_.max_asset_bytes);
        job->output = options_.data_dir / "jobs" / id / "output";
        if (stream_) job->spool=std::make_shared<PageSpool>(job->output);
        job->priority = priority;
        job->upload_bytes = upload_bytes;
        job->uploaded = uploaded;
        job->source = fs::absolute(input).string();
        if (memory_) job->memory = std::make_shared<memory::File>();
        {
            std::lock_guard<std::mutex> guard(mutex_);
            if (!reservations_.count(id)) throw std::runtime_error("job reservation missing");
            if (!jobs_.emplace(id, job).second) throw std::runtime_error("duplicate job ID");
            job->turn = job->sequence = sequence_++;
            try {
                if (lease_seconds_) arm_locked(*job);
                waiting_.push(job);
            } catch (...) {
                disarm_locked(*job);
                jobs_.erase(id);
                throw;
            }
            reservations_.erase(id);
            ++active_jobs_;
            ++admitted_;
        }
        changed_.notify_all();
    }
    fs::path approved_path(const std::string& path) const {
        if (options_.allowed_root.empty()) throw std::runtime_error("server-side paths are disabled");
        const fs::path value = fs::canonical(path);
        if (!below(options_.allowed_root, value) || !fs::is_regular_file(value))
            throw std::runtime_error("path is not a regular file inside allowed input root");
        return value;
    }
    Json accepted(const std::string& id) const {
        Json value = {{"id", id}, {"status", "queued"}, {"status_url", "/v1/jobs/" + id}};
        if (lease_seconds_) value["job_lease"] = lease_info();
        return value;
    }
    Json status(const std::string& id, bool heartbeat = false) {
        std::lock_guard<std::mutex> guard(mutex_);
        auto item = jobs_.find(id);
        if (item == jobs_.end()) throw std::out_of_range("job not found");
        if (item->second->deleting) throw std::logic_error("job deletion in progress");
        auto& job = item->second;
        expire_locked(job);
        if (heartbeat && job->deadline == LeaseClock::time_point{})
            throw std::logic_error("no active lease");
        if (job->deadline != LeaseClock::time_point{} && (heartbeat || renew_on_poll_)) {
            arm_locked(*job);
            ++renewed_;
        }
        return status_locked(*job);
    }
    Json list(int offset, int limit, const std::string& state) {
        std::lock_guard<std::mutex> guard(mutex_);
        std::vector<std::shared_ptr<Job>> entries;
        for (const auto& [id, job] : jobs_)
            if (!job->deleting && (state.empty() || job->state == state)) entries.push_back(job);
        std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
            return a->sequence < b->sequence;
        });
        Json items = Json::array();
        for (size_t i = size_t(offset); i < entries.size() && items.size() < size_t(limit); ++i)
            items.push_back(status_locked(*entries[i]));
        return {{"items", items}, {"total", entries.size()}, {"offset", offset}, {"limit", limit}};
    }
    Json cancel(const std::string& id) {
        std::lock_guard<std::mutex> guard(mutex_);
        const auto it = jobs_.find(id);
        if (it == jobs_.end()) throw std::out_of_range("job not found");
        auto job = it->second;
        if (job->deleting) throw std::logic_error("job deletion in progress");
        if (job->state == "cancelled" || job->state == "cancelling") return status_locked(*job);
        if (terminal(job->state)) throw std::logic_error("completed job cannot be cancelled");
        cancel_locked(job, "cancelled by request");
        return status_locked(*job);
    }
    void remove(const std::string& id) {
        {
            std::lock_guard<std::mutex> guard(mutex_);
            const auto it = jobs_.find(id);
            if (it == jobs_.end()) throw std::out_of_range("job not found");
            const auto& job = it->second;
            if (job->deleting || !terminal(job->state) || job->reader_running ||
                job->pages_running || job->finalizer_running)
                throw std::logic_error("job is still active or deletion is in progress");
            job->deleting = true;
        }
        // Delete only the owned staging directory, never the submitted external path.
        try { fs::remove_all(options_.data_dir / "jobs" / id); }
        catch (...) {
            std::lock_guard<std::mutex> guard(mutex_);
            jobs_.at(id)->deleting = false;
            throw;
        }
        std::lock_guard<std::mutex> guard(mutex_);
        jobs_.erase(id);
    }
    fs::path source_file(const std::string& id) {
        std::lock_guard<std::mutex> guard(mutex_);
        const auto it = jobs_.find(id);
        if (it == jobs_.end()) throw std::out_of_range("job not found");
        if (it->second->deleting) throw std::logic_error("job deletion in progress");
        if (!it->second->uploaded) throw std::logic_error("path-based source is not managed by the service");
        return it->second->input;
    }
    Json metrics() {
        std::lock_guard<std::mutex> guard(mutex_);
        return {{"active_jobs", active_jobs_}, {"reserved_jobs", reservations_.size()},
                {"job_lease", {{"enabled", lease_seconds_ > 0}, {"active", deadlines_.size()},
                               {"renewed_total", renewed_}, {"expired_total", expired_}}},
                {"queued_documents", waiting_.size()}, {"queued_pages", pages_.size()},
                {"queued_page_bytes", queued_page_bytes_},
                {"reserved_page_bytes", 0},
                {"inflight_upload_bytes", inflight_upload_bytes_},
                {"admitted_total", admitted_}, {"succeeded_total", succeeded_},
                {"failed_total", failed_}, {"cancelled_total", cancelled_},
                {"rejected_total", rejected_},
                {"draining_failed_jobs", draining_failed_jobs_},
                {"resource_admission", admission_ ? admission_->metrics() : Json{{"enabled",false}}},
                {"admission_aimd", admission_ ? admission_->metrics() :
                    Json{{"enabled", false}, {"limit", options_.max_active_jobs}}},
                {"memory_budget", memory_ ? memory_->metrics() : Json{{"enabled", false}}},
                {"allocator", heap_monitor_.metrics()},
                {"pdfium", pdfium_metrics()},
                {"models", pipeline_.model_metrics()},
                {"endpoints", pipeline_.endpoint_metrics()},
                {"recognition", pipeline_.recognition_metrics()}};
    }
    fs::path result_file(const std::string& id, const std::string& format) {
        std::lock_guard<std::mutex> guard(mutex_);
        auto it = jobs_.find(id);
        if (it == jobs_.end()) throw std::out_of_range("job not found");
        if (it->second->deleting) throw std::logic_error("job deletion in progress");
        if (it->second->state != "succeeded") throw std::logic_error("result is not ready");
        if (format == "json") return it->second->output / "result.json";
        if (format == "markdown") return it->second->output / "result.md";
        throw std::runtime_error("format must be json or markdown");
    }
    fs::path asset_file(const std::string& id, const std::string& name) {
        if (name.empty() || name.find('/') != std::string::npos ||
            name.find('\\') != std::string::npos || name == "." || name == ".." ||
            name.size() < 5 || name.substr(name.size() - 4) != ".png")
            throw std::runtime_error("invalid asset name");
        std::lock_guard<std::mutex> guard(mutex_);
        auto it = jobs_.find(id);
        if (it == jobs_.end()) throw std::out_of_range("job not found");
        if (it->second->deleting) throw std::logic_error("job deletion in progress");
        if (it->second->state != "succeeded") throw std::logic_error("result is not ready");
        return it->second->output / "assets" / name;
    }
    const Options& options() const { return options_; }
};

namespace {
struct Request {
    bool head = false;
    bool upload = false;
    bool submitted = false;
    bool rejected = false;
    unsigned error_status = 400;
    std::string error;
    std::string body, id;
    fs::path spool, staged_folder;
    std::ofstream file;
    size_t bytes = 0;
    int priority = 0;
};
struct Http {
    ServerScheduler& scheduler;
    std::atomic<uint64_t> opened{0}, closed{0}, active{0};
    std::atomic<int> peak_fd{-1};
    static void connection(void* context, MHD_Connection* conn, void**,
                           MHD_ConnectionNotificationCode code) {
        auto& http = *static_cast<Http*>(context);
        if (code == MHD_CONNECTION_NOTIFY_STARTED) {
            ++http.opened;
            ++http.active;
            if (const auto* info = MHD_get_connection_info(conn, MHD_CONNECTION_INFO_CONNECTION_FD)) {
                int peak = http.peak_fd.load();
                const int fd = info->connect_fd;
                while (fd > peak && !http.peak_fd.compare_exchange_weak(peak, fd)) {}
            }
        } else if (code == MHD_CONNECTION_NOTIFY_CLOSED) {
            --http.active;
            ++http.closed;
        }
    }
    Json transport_metrics() const {
        Json value = {{"poller", "poll"}, {"connections_active", active.load()},
                      {"connections_limit", scheduler.options().http_connections},
                      {"opened_total", opened.load()}, {"closed_total", closed.load()},
                      {"peak_accepted_fd", peak_fd.load()}};
        struct rlimit limit{};
        if (!getrlimit(RLIMIT_NOFILE, &limit)) value["nofile_soft"] = limit.rlim_cur;
        return value;
    }
    static MHD_Result handler(void* context, MHD_Connection* conn, const char* url,
                              const char* method, const char*, const char* data,
                              size_t* size, void** cls) {
        return static_cast<Http*>(context)->handle(conn, url, method, data, size, cls);
    }
    static void completed(void* context, MHD_Connection*, void** cls, MHD_RequestTerminationCode) {
        auto* request = static_cast<Request*>(*cls);
        if (request && !request->submitted && !request->id.empty()) {
            request->file.close();
            std::error_code ignored;
            if (!request->staged_folder.empty()) fs::remove_all(request->staged_folder, ignored);
            static_cast<Http*>(context)->scheduler.release_reservation(
                request->id, request->upload ? request->bytes : 0);
        }
        delete request;
        *cls = nullptr;
    }
    MHD_Result handle(MHD_Connection* conn, const std::string& url, const std::string& method,
                      const char* data, size_t* size, void** cls) {
        auto* request = static_cast<Request*>(*cls);
        if (!request) {
            auto entry = std::make_unique<Request>();
            const std::string auth = scheduler.options().api_key;
            if (!auth.empty()) {
                const char* header = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, "Authorization");
                if (!header || ("Bearer " + auth) != header)
                    return failure(conn, MHD_HTTP_UNAUTHORIZED, "unauthorized");
            }
            if (method == "POST" && (url == "/v1/jobs" || url == "/v1/jobs/upload")) {
                const char* header = MHD_lookup_connection_value(conn, MHD_HEADER_KIND, "Content-Length");
                if (header) {
                    try {
                        const uint64_t len = std::stoull(header);
                        if (len > (url == "/v1/jobs" ? 65536ULL : scheduler.options().max_upload_bytes))
                            return failure(conn, MHD_HTTP_CONTENT_TOO_LARGE, "request body too large");
                    } catch (const std::exception&) {
                        return failure(conn, MHD_HTTP_BAD_REQUEST, "invalid Content-Length");
                    }
                }
                if (const char* mode = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "head")) {
                    if (std::string(mode) != "1" && std::string(mode) != "0")
                        return failure(conn, MHD_HTTP_BAD_REQUEST, "head must be 0 or 1");
                    entry->head = *mode == '1';
                    if (entry->head && !scheduler.options().allow_head)
                        return failure(conn, MHD_HTTP_FORBIDDEN, "head mode is disabled");
                }
                entry->upload = url == "/v1/jobs/upload";
                try {
                    if (entry->upload) {
                        const char* ext = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "extension");
                        if (!ext) return failure(conn, MHD_HTTP_BAD_REQUEST, "extension query is required");
                        const std::string suffix = extension(ext);
                        const char* pr = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "priority");
                        if (pr) {
                            const Json value = Json::parse(pr);
                            entry->priority = number({{"priority", value}}, "priority", 0, -1000000, 1000000);
                        }
                        entry->id = scheduler.reserve();
                        entry->staged_folder = scheduler.staging(entry->id);
                        entry->spool = entry->staged_folder / ("source" + suffix);
                        entry->file.open(entry->spool, std::ios::binary | std::ios::trunc);
                        if (!entry->file) throw std::runtime_error("cannot create uploaded file");
                    } else entry->id = scheduler.reserve();
                } catch (const CapacityError& e) {
                    if (!entry->id.empty()) scheduler.release_reservation(entry->id, 0);
                    return capacity_failure(conn, e);
                } catch (const std::exception& e) {
                    if (!entry->id.empty()) {
                        entry->file.close();
                        std::error_code ignored;
                        if (!entry->staged_folder.empty()) fs::remove_all(entry->staged_folder, ignored);
                        scheduler.release_reservation(entry->id, 0);
                    }
                    return failure(conn, MHD_HTTP_BAD_REQUEST, e.what());
                }
            }
            *cls = entry.release();
            return MHD_YES;
        }
        if (method == "POST" && (url == "/v1/jobs" || url == "/v1/jobs/upload")) {
            if (*size) {
                if (request->bytes > (request->upload ? scheduler.options().max_upload_bytes : 65536)
                        - std::min(*size, request->upload ? scheduler.options().max_upload_bytes : size_t(65536)) ||
                    *size > (request->upload ? scheduler.options().max_upload_bytes : size_t(65536))) {
                    request->rejected = true;
                    request->error_status = MHD_HTTP_CONTENT_TOO_LARGE;
                    request->error = "request body too large";
                } else if (!request->rejected) {
                    if (request->upload) {
                        if (!scheduler.charge_upload(*size)) {
                            request->rejected = true;
                            request->error_status = MHD_HTTP_TOO_MANY_REQUESTS;
                            request->error = "inflight upload byte limit reached";
                        } else {
                            request->bytes += *size;
                            request->file.write(data, std::streamsize(*size));
                        }
                        if (!request->rejected && !request->file) {
                            request->rejected = true;
                            request->error_status = MHD_HTTP_INTERNAL_SERVER_ERROR;
                            request->error = "cannot write uploaded file";
                        }
                    } else { request->body.append(data, *size); request->bytes += *size; }
                }
                *size = 0;
                return MHD_YES;
            }
            if (request->rejected) {
                if (request->error_status == MHD_HTTP_TOO_MANY_REQUESTS)
                    return capacity_failure(conn, CapacityError(request->error_status, request->error.c_str()));
                return failure(conn, request->error_status, request->error);
            }
            try {
                if (request->upload) {
                    request->file.close();
                    if (!request->file) throw std::runtime_error("uploaded file flush failed");
                    if (!request->bytes) throw std::runtime_error("empty upload");
                    scheduler.submit(request->id, request->spool, request->priority, request->bytes, true, request->head);
                    request->submitted = true;
                    return respond(conn, MHD_HTTP_ACCEPTED,
                        scheduler.accepted(request->id).dump());
                }
                const Json item = Json::parse(request->body);
                if (!item.is_object()) throw std::runtime_error("job body must be an object");
                const std::string input = item.at("path").get<std::string>();
                const int priority = number(item, "priority", 0, -1000000, 1000000);
                const fs::path source = scheduler.approved_path(input);
                request->staged_folder = scheduler.staging(request->id);
                scheduler.submit(request->id, source, priority, 0, false, request->head);
                request->submitted = true;
                return respond(conn, MHD_HTTP_ACCEPTED,
                    scheduler.accepted(request->id).dump());
            } catch (const CapacityError& e) {
                return capacity_failure(conn, e);
            } catch (const std::exception& e) {
                return failure(conn, MHD_HTTP_BAD_REQUEST, e.what());
            }
        }
        if (method == "GET" && url == "/healthz")
            return respond(conn, MHD_HTTP_OK, R"({"status":"ok"})");
        if (method == "GET" && url == "/v1/metrics") {
            auto metrics = scheduler.metrics();
            metrics["http"] = transport_metrics();
            return respond(conn, MHD_HTTP_OK, metrics.dump());
        }
        if (method == "GET" && url == "/v1/jobs") {
            try {
                const auto query_number = [&](const char* key, int fallback, int low, int high) {
                    const char* value = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, key);
                    return value ? number({{key, Json::parse(value)}}, key, fallback, low, high) : fallback;
                };
                const int offset = query_number("offset", 0, 0, 1000000);
                const int limit = query_number("limit", 50, 1, 200);
                const char* filter = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "status");
                const std::string state = filter ? filter : "";
                if (!state.empty() && !std::set<std::string>{"queued", "reading", "processing",
                    "finalizing", "cancelling", "cancelled", "succeeded", "failed"}.count(state))
                    throw std::runtime_error("invalid status filter");
                return respond(conn, MHD_HTTP_OK, scheduler.list(offset, limit, state).dump());
            } catch (const std::exception& e) {
                return failure(conn, MHD_HTTP_BAD_REQUEST, e.what());
            }
        }
        if (*size) { *size = 0; return failure(conn, MHD_HTTP_BAD_REQUEST, "request body not supported"); }
        const std::string prefix = "/v1/jobs/";
        if (url.compare(0, prefix.size(), prefix) != 0)
            return failure(conn, MHD_HTTP_NOT_FOUND, "not found");
        const std::string tail = url.substr(prefix.size());
        const size_t slash = tail.find('/');
        const std::string id = tail.substr(0, slash);
        if (id.empty() || id.size() > 64 ||
            !std::all_of(id.begin(), id.end(), [](unsigned char c) { return std::isxdigit(c); }))
            return failure(conn, MHD_HTTP_BAD_REQUEST, "invalid job ID");
        try {
            if (slash == std::string::npos) {
                if (method == "GET") return respond(conn, MHD_HTTP_OK, scheduler.status(id).dump());
                if (method == "DELETE") {
                    scheduler.remove(id);
                    return respond(conn, MHD_HTTP_NO_CONTENT, "");
                }
                return failure(conn, MHD_HTTP_METHOD_NOT_ALLOWED, "unsupported method");
            }
            const std::string subpath = tail.substr(slash);
            if (subpath == "/renew" && method == "POST") {
                try { return respond(conn, MHD_HTTP_OK, scheduler.status(id, true).dump()); }
                catch (const std::out_of_range&) { throw; }
                catch (const std::logic_error&) { return failure(conn, MHD_HTTP_CONFLICT, "no active lease"); }
            }
            if (subpath == "/cancel" && method == "POST") {
                auto state = scheduler.cancel(id);
                const bool done = state.at("status") == "cancelled";
                return respond(conn, done ? MHD_HTTP_OK : MHD_HTTP_ACCEPTED, state.dump());
            }
            if (method != "GET") return failure(conn, MHD_HTTP_METHOD_NOT_ALLOWED, "unsupported method");
            if (subpath == "/source")
                return respond_file(conn, scheduler.source_file(id), scheduler.options().max_upload_bytes,
                                    "application/octet-stream");
            if (subpath == "/result") {
                const char* format = MHD_lookup_connection_value(conn, MHD_GET_ARGUMENT_KIND, "format");
                const std::string kind = format ? format : "json";
                const auto file = scheduler.result_file(id, kind);
                return respond_file(conn, file, scheduler.options().max_result_bytes,
                    kind == "json" ? "application/json; charset=utf-8" : "text/markdown; charset=utf-8");
            }
            const std::string assets = "/assets/";
            if (subpath.compare(0, assets.size(), assets) == 0) {
                const auto file = scheduler.asset_file(id, subpath.substr(assets.size()));
                return respond_file(conn, file, scheduler.options().max_asset_bytes, "image/png");
            }
            return failure(conn, MHD_HTTP_NOT_FOUND, "not found");
        } catch (const std::out_of_range&) {
            return failure(conn, MHD_HTTP_NOT_FOUND, "job not found");
        } catch (const std::logic_error&) {
            return failure(conn, MHD_HTTP_CONFLICT, "result is not ready");
        } catch (const std::exception& e) {
            return failure(conn, MHD_HTTP_BAD_REQUEST, e.what());
        }
    }
};
} // namespace
} // namespace omniocr

int main(int argc, char** argv) {
    omniocr::heap::initialize();

    using namespace omniocr;
    try {
        Options options;
        if (argc == 2 && std::string(argv[1]) == "--help") {
            std::cout << "omniocr-server --config CONFIG [--data-dir DIR] [--allowed-input-root DIR]"
                         " [--host 127.0.0.1] [--port 8080] [--page-workers N] [--box-workers N]"
                         " [--document-workers N] [--max-queued-pages N]"
                         " [--max-upload-bytes N] [--max-jobs N] [--max-active-jobs N]"
                         " [--max-inflight-upload-bytes N] [--max-queued-page-bytes N]"
                         " [--max-result-bytes N] [--max-asset-bytes N]"
                         " [--http-connections N] [--connection-timeout-seconds N]"
                         " [--api-key-env NAME]\n";
            return 0;
        }
        std::map<std::string, std::string> args;
        for (int i = 1; i < argc; ++i) {
            const std::string key = argv[i];
            if (key != "--config" && key != "--data-dir" && key != "--allowed-input-root" &&
                key != "--host" && key != "--port" && key != "--page-workers" &&
                key != "--box-workers" &&
                key != "--document-workers" && key != "--max-queued-pages" &&
                key != "--max-upload-bytes" && key != "--max-jobs" &&
                key != "--max-active-jobs" && key != "--max-inflight-upload-bytes" &&
                key != "--max-queued-page-bytes" &&
                key != "--max-result-bytes" && key != "--max-asset-bytes" &&
                key != "--http-connections" &&
                key != "--connection-timeout-seconds" &&
                key != "--api-key-env")
                throw std::runtime_error("unknown option: " + key);
            if (++i >= argc || args.count(key)) throw std::runtime_error("duplicate or missing option: " + key);
            args[key] = argv[i];
        }
        if (!args.count("--config"))
            throw std::runtime_error("--config is required");
        auto parse = [&](const char* key, int fallback, int low, int high) {
            if (!args.count(key)) return fallback;
            const auto& value = args.at(key);
            size_t consumed = 0;
            const long long n = std::stoll(value, &consumed);
            if (consumed != value.size() || n < low || n > high)
                throw std::runtime_error(std::string(key) + " out of range");
            return int(n);
        };
        options.config = fs::canonical(args.at("--config"));
        const auto config = load_config(options.config);
        const auto server = config.value("server", Json::object());
        const auto execution = config.value("execution", Json::object());
        if (args.count("--data-dir")) options.data_dir = fs::absolute(args.at("--data-dir")).lexically_normal();
        else if (server.contains("data_dir")) options.data_dir = server.at("data_dir").get<std::string>();
        else throw std::runtime_error("--data-dir or server.data_dir is required");
        if (args.count("--allowed-input-root"))
            options.allowed_root = fs::canonical(args.at("--allowed-input-root"));
        else if (server.contains("allowed_input_root"))
            options.allowed_root = fs::canonical(server.at("allowed_input_root").get<std::string>());
        options.allow_head = server.value("allow_head", true);
        options.host = args.count("--host") ? args.at("--host") : server.value("host", options.host);
        if (options.host != "127.0.0.1" && options.host != "0.0.0.0")
            throw std::runtime_error("--host supports 127.0.0.1 or 0.0.0.0");
        options.port = static_cast<unsigned short>(parse("--port", server.value("port", 8080), 1, 65535));
        options.page_workers = parse("--page-workers", execution.value("page_workers", execution.value("workers", 4)), 1, 128);
        options.box_workers = parse("--box-workers", execution.value("box_workers", 1), 1, 128);
        options.document_workers = parse("--document-workers", execution.value("document_workers", 2), 1, 32);
        options.max_queued_pages = parse("--max-queued-pages", execution.value("max_queued_pages", 2), 1, 256);
        options.max_jobs = size_t(parse("--max-jobs", server.value("max_jobs", 1000), 1, 100000));
        options.max_active_jobs = size_t(parse("--max-active-jobs", server.value("max_active_jobs", 64), 1, 100000));
        options.http_connections = unsigned(parse("--http-connections", server.value("http_connections", 128), 16, 1024));
        options.connection_timeout_seconds = unsigned(parse("--connection-timeout-seconds",
            server.value("connection_timeout_seconds", 30), 1, 3600));
        options.max_upload_bytes = size_t(parse("--max-upload-bytes", server.value("max_upload_bytes", 64*1024*1024), 1, 512*1024*1024));
        auto parse_bytes = [&](const char* key, size_t fallback) {
            if (!args.count(key)) return fallback;
            size_t consumed = 0;
            const auto& value = args.at(key);
            const auto n = std::stoull(value, &consumed);
            if (consumed != value.size() || n == 0 || n > (1ULL << 40) ||
                n > std::numeric_limits<size_t>::max())
                throw std::runtime_error(std::string(key) + " out of range");
            return size_t(n);
        };
        options.max_inflight_upload_bytes = parse_bytes(
            "--max-inflight-upload-bytes", server.value("max_inflight_upload_bytes", options.max_inflight_upload_bytes));
        options.max_queued_page_bytes = parse_bytes(
            "--max-queued-page-bytes", server.value("max_queued_page_bytes", options.max_queued_page_bytes));
        options.max_result_bytes = parse_bytes(
            "--max-result-bytes", server.value("max_result_bytes", options.max_result_bytes));
        options.max_asset_bytes = parse_bytes(
            "--max-asset-bytes", server.value("max_asset_bytes", options.max_asset_bytes));
        const auto api_key_env = args.count("--api-key-env") ? args.at("--api-key-env") :
            server.value("api_key_env", std::string{});
        if (!api_key_env.empty()) {
            const char* value = std::getenv(api_key_env.c_str());
            if (!value || !*value) throw std::runtime_error("API key environment variable is missing or empty");
            options.api_key = value;
        }
        if (options.host == "0.0.0.0" && options.api_key.empty())
            throw std::runtime_error("non-loopback binding requires server.api_key_env or --api-key-env");
        fs::create_directories(options.data_dir);
        ServerScheduler scheduler(config, options);
        Http http{scheduler};
        // select() rejects sockets numbered >= FD_SETSIZE even when very
        // few HTTP clients are connected. Model handles share this fd table.
        if (MHD_is_feature_supported(MHD_FEATURE_POLL) != MHD_YES)
            throw std::runtime_error("libmicrohttpd must support poll for high-numbered sockets");
        const auto flags = MHD_USE_INTERNAL_POLLING_THREAD | MHD_USE_THREAD_PER_CONNECTION |
                           MHD_USE_POLL | MHD_USE_ERROR_LOG;
        sockaddr_in bind_address{};
        bind_address.sin_family = AF_INET;
        bind_address.sin_port = htons(options.port);
        if (inet_pton(AF_INET, options.host.c_str(), &bind_address.sin_addr) != 1)
            throw std::runtime_error("invalid IPv4 bind address");
        struct MHD_Daemon* daemon = MHD_start_daemon(flags, options.port, nullptr, nullptr,
            &Http::handler, &http, MHD_OPTION_SOCK_ADDR, &bind_address,
            MHD_OPTION_CONNECTION_TIMEOUT, options.connection_timeout_seconds,
            MHD_OPTION_CONNECTION_LIMIT, options.http_connections,
            MHD_OPTION_NOTIFY_CONNECTION, &Http::connection, &http,
            MHD_OPTION_NOTIFY_COMPLETED, &Http::completed, &http, MHD_OPTION_END);
        if (!daemon) throw std::runtime_error("could not start HTTP server");
        std::signal(SIGINT, stop_server);
        std::signal(SIGTERM, stop_server);
        std::cout << "OmniOCR REST server listening on " << options.host << ':' << options.port << '\n';
        while (!stopping) std::this_thread::sleep_for(std::chrono::milliseconds(100));
        MHD_stop_daemon(daemon);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "omniocr-server: " << e.what() << '\n';
        return 1;
    }
}
