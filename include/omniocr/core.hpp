#pragma once
#include <nlohmann/json.hpp>
#include "omniocr/cancellation.hpp"
#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <map>
#include <limits>
#include <optional>
#include <string>
#include <vector>

namespace omniocr {
using Json = nlohmann::json;
namespace fs = std::filesystem;

struct ImageLimits {
    uint64_t max_pixels = 100000000;
    int max_width = std::numeric_limits<int>::max();
    int max_height = std::numeric_limits<int>::max();
};
ImageLimits image_file_limits(const Json& document_settings);

struct Image {
    int width = 0, height = 0;
    std::vector<uint8_t> rgb;
    static Image load(const fs::path&, uint64_t max_pixels);
    static Image load(const fs::path&, const ImageLimits&);
    std::array<int, 4> crop_bounds(const std::array<double, 4>&) const;
    Image crop(const std::array<double, 4>&) const;
    Image resize(int w, int h) const;
    Image rotate(int degrees) const;
    std::vector<uint8_t> png() const;
};
struct Box {
    std::string type, raw_type;
    std::array<double, 4> bbox{};
    double score = 1;
    int order = 0, rotation = 0; // legacy v1 order field
    std::optional<int> reading_order; // null means excluded from body ordering
    size_t source_index = 0;
    std::vector<std::array<double, 2>> polygon; // original rendered page pixel coordinates
    std::optional<std::array<double, 4>> crop_bbox; // OCR crop may differ from detector bbox
    Json provenance = Json::object(), extensions = Json::object();
};
struct Region {
    Box box;
    std::string model, text, raw_text, error, asset;
};
struct Page {
    int number = 0, width = 0, height = 0;
    std::vector<Region> regions;
};
struct Document {
    std::string source;
    std::vector<Page> pages;
};

class Model {
public:
    virtual ~Model() = default;
    virtual Json infer(const Image&, const std::string& prompt) = 0;
    // Only recognition crops have a detector score. Keep existing backends
    // source compatible when they do not consume box metadata.
    virtual Json infer_scored(const Image& image, const std::string& prompt, std::optional<double>) {
        return infer(image, prompt);
    }
    struct BatchInput {
        const Image* image;
        std::string prompt;
        std::optional<double> score = std::nullopt;
    };
    // Only native batch-capable backends opt in. An ordinary plugin keeps its
    // v1 single-request behavior and cannot silently serialize a batch.
    virtual bool supports_batch() const { return false; }
    virtual std::vector<Json> infer_batch(const std::vector<BatchInput>&);
    // Optional usage for feedback calibration. The pool never requires it.
    virtual size_t last_response_bytes() const { return 0; }
    virtual size_t last_usage_tokens() const { return 0; }
    virtual size_t last_completion_tokens() const { return 0; }
};
using ModelFactory = std::function<std::unique_ptr<Model>(const Json&, size_t)>;
std::unique_ptr<Model> make_model(const Json&, size_t instance);

// Registry owns one bounded pool per model ID. Calls using the same ID share it.
class ModelRegistry {
public:
    explicit ModelRegistry(const Json& models, ModelFactory factory = make_model,
                           const Json& endpoints = Json::object());
    ~ModelRegistry();
    ModelRegistry(const ModelRegistry&) = delete;
    ModelRegistry& operator=(const ModelRegistry&) = delete;
    std::array<int, 2> input_size(const std::string& id, const Image&) const;
    uint64_t estimated_workspace_bytes(const std::string& id, const Image&, size_t prompt_bytes = 0) const;
    Json infer(const std::string& id, const Image&, const std::string& prompt,
               std::array<int, 2>* actual_size = nullptr, std::optional<double> score = std::nullopt);
    size_t recognition_capacity(const std::map<std::string,std::vector<Json>>& routes) const;
    Json scheduler_metrics();
    Json endpoint_metrics();
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

Json normalize_config(const Json&);
Json load_config(const fs::path&);
void validate_config(const Json&);
std::vector<Box> parse_layout(const Json& response, const Json& layout, int width, int height);
std::vector<Box> postprocess_boxes(std::vector<Box>, const Json& settings, const Image&,
    const std::function<std::vector<Box>(const Image&)>& redetect = {});
void finalize_composite_page(Page&, const Json& settings, const fs::path& output_dir);
void postprocess_document(Document&, const Json& settings);
std::string base64(const std::vector<uint8_t>&);
Json post_json(const Json& settings, const Json& payload);

// Linux process isolation, argv only (no shell), timeout kills/reaps process group.
std::string run_process(const std::vector<std::string>& argv, int timeout_seconds);
class TempDir {
public:
    TempDir();
    ~TempDir();
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    fs::path path;
};
const std::vector<std::string>& supported_input_extensions();
bool supports_input_extension(std::string extension);
void csv_to_html(const fs::path& input, const fs::path& output, const Json& settings);
void read_tiff(const fs::path&, const Json&, const std::function<void(int, const Image&)>&);
void read_document(const fs::path&, const Json& settings,
                   const std::function<void(int, const Image&)>& consume);

// Higher priority pages are selected before lower priority ready pages.
// Priority affects only waiting pages; running inference is not preempted.
struct BatchJob {
    fs::path input, output_dir;
    int priority = 0;
};
struct BatchOptions {
    int page_workers = 0;          // 0: use execution.page_workers (or workers)
    int box_workers = 0;           // 0: use execution.box_workers
    int max_active_documents = 0;  // 0: use execution.document_workers
    int max_queued_pages = 0;      // 0: use execution.max_queued_pages
};
struct BatchResult {
    Document document;
    std::string error;            // document-level failure; other jobs continue
};
class RecognitionTaskPool;
class MemoryLease;
struct HeadCapture;
class Pipeline {
public:
    explicit Pipeline(Json config, ModelFactory factory = make_model);
    ~Pipeline();
    Document run(const fs::path& input, const fs::path& output_dir);
    // One shared model registry, bounded page workers, independent document results.
    // Returned entries match the original job ordering; page numbers remain ascending.
    std::vector<BatchResult> run_batch(const std::vector<BatchJob>& jobs,
                                       BatchOptions options = {});
    Json endpoint_metrics() { return models_->endpoint_metrics(); }
    Json model_metrics() { return models_->scheduler_metrics(); }
    Json recognition_metrics();
private:
    friend class ServerScheduler;  // Persistent REST dispatcher shares the bounded model registry.
    using BoxSubmit = std::function<std::future<void>(std::function<void()>)>;
    using PageDone = std::function<void(Page,std::exception_ptr)>;
    void drain_recognition();
    Page process_page(int number, const Image& image, const fs::path& output_dir,
                      int box_workers, const BoxSubmit& submit = {},
                      const CancellationToken& cancel = {},
                      MemoryLease* memory = nullptr, MemoryLease* result = nullptr,
                      const fs::path& source = {}, HeadCapture* head = nullptr,
                      PageDone complete = {}, std::function<void()> prepared = {});
    uint64_t estimated_page_resident_bytes(int width, int height) const;
    Json config_;
    std::map<std::string, std::vector<Json>> recognition_stages_;
    std::unique_ptr<ModelRegistry> models_;
    std::unique_ptr<RecognitionTaskPool> recognition_pool_;
};
Json document_json(const Document&, int schema_version = 0);
std::string document_markdown(const Document&);
std::string table_to_html(const std::string&);
void write_outputs(const Document&, const fs::path& directory, const std::string& format,
                   int schema_version = 0);
} // namespace omniocr
