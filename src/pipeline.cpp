#include "image_cache.hpp"
#include "head_capture.hpp"
#include "document_reader.hpp"
#include "omniocr/core.hpp"
#include "omniocr/plugins.hpp"
#include "recognition_pool.hpp"
#include "model_stage.hpp"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace omniocr {
namespace {
uint64_t json_resident_bytes(const Json& value) {
    uint64_t bytes = 128; // node storage, allocator and container overhead
    if (value.is_string()) return memory::add(bytes, value.get_ref<const std::string&>().capacity());
    if (value.is_structured()) {
        for (auto it = value.begin(); it != value.end(); ++it) {
            if (value.is_object()) bytes = memory::add(bytes, it.key().capacity());
            bytes = memory::add(bytes, json_resident_bytes(*it));
        }
    }
    return bytes;
}
uint64_t box_resident_bytes(const Box& b) {
    using namespace memory;
    auto bytes = add(mul(b.polygon.capacity(), sizeof(b.polygon[0])), add(b.type.capacity(), b.raw_type.capacity()));
    return add(bytes, add(json_resident_bytes(b.provenance), json_resident_bytes(b.extensions)));
}
std::vector<Json> recognition_stages(const Json& route) {
    if (route.contains("candidates")) {
        std::vector<Json> stages;
        for (const auto& item : route.at("candidates")) {
            // Preserve custom route options, override with binding-specific choices.
            auto stage = route;
            stage.erase("candidates");
            stage.update(item);
            stages.push_back(std::move(stage));
        }
        return stages;
    }
    if (!route.contains("models")) return {route};
    std::vector<Json> stages;
    for (const auto& id : route.at("models")) {
        auto stage = route;
        stage["model"] = id;
        if (route.contains("binding_ids") && route.at("binding_ids").contains(id.get<std::string>()))
            stage["binding_id"] = route.at("binding_ids").at(id.get<std::string>());
        stages.push_back(std::move(stage));
    }
    return stages;
}
struct BudgetedCrop {
    MemoryLease memory; // release after image and its storage are destroyed
    Image image;
    BudgetedCrop(MemoryLease&& lease, Image&& crop)
        : memory(std::move(lease)), image(std::move(crop)) {}
    ~BudgetedCrop() { image_cache().recycle(std::move(image.rgb)); }
};
} // namespace
uint64_t Pipeline::estimated_page_resident_bytes(int width, int height) const {
    using namespace memory;
    const auto pixels = uint64_t(width) * height;
    const Image shape{width, height, {}};
    uint64_t bytes = mul(pixels, 3);
    if (config_.contains("page_model")) {
        const auto& stage = config_.at("page_model");
        return add(bytes, stage_workspace(*models_, stage, shape, stage.value("prompt", "OCR:")));
    }
    const auto& layout = config_.at("layout");
    if (config_.contains("postprocess") && config_.at("postprocess").contains("composite") &&
        config_.at("postprocess").at("composite").value("enabled", false))
        bytes = add(bytes, mul(pixels, 3)); // masked redetection copy
    const auto prompt = layout.value("prompt", layout.at("provider") == "mineru" ? "\nLayout Detection:" : "");
    return add(bytes, stage_workspace(*models_, layout, shape, prompt));
}
Pipeline::Pipeline(Json config, ModelFactory factory) : config_(normalize_config(config)) {
    validate_config(config_);
    if (config_.contains("routes")) for (const auto& [type, route] : config_.at("routes").items())
        if (route.value("action", "recognize") == "recognize")
            recognition_stages_.emplace(type, recognition_stages(route));
    models_ = std::make_unique<ModelRegistry>(config_.at("models"), std::move(factory),
        config_.value("endpoint_concurrency",Json::object()));
    auto settings = config_.value("execution", Json::object())
        .value("async_recognition", Json::object());
    if (settings.value("enabled", false) && !recognition_stages_.empty()) {
        if (!settings.contains("workers")) {
            const auto count=models_->recognition_capacity(recognition_stages_);
            settings["workers"]=std::min({count,size_t(128),settings.value("max_requests",size_t(256))});
        }
        recognition_pool_ = std::make_unique<RecognitionTaskPool>(settings);
    }
}
Pipeline::~Pipeline() = default;
void Pipeline::drain_recognition() { recognition_pool_.reset(); }
Json Pipeline::recognition_metrics() {
    return recognition_pool_ ? recognition_pool_->metrics() : Json{{"enabled", false}};
}
Page Pipeline::process_page(int number, const Image& image, const fs::path& output_dir,
                            int box_workers, const BoxSubmit& submit, const CancellationToken& cancel,
                            MemoryLease* budget, MemoryLease* result_budget, const fs::path& source, HeadCapture* head,
                            PageDone complete, std::function<void()> prepared) {
    CancellationScope page_scope(cancel.get());
    throw_if_cancelled();
    if (head) {
        const double scale = std::min(1., 1920. / std::max(image.width, image.height));
        const int w = std::max(1, int(image.width * scale)), h = std::max(1, int(image.height * scale));
        auto scratch = budget ? budget->reserve(memory::box, 35ULL*w*h + 3*memory::MiB) : MemoryLease{};
        const auto name = "head-page-" + std::to_string(number) + ".png";
        if (scale < 1) head->save(image.resize(w, h), output_dir, name);
        else head->save(image, output_dir, name);
        throw_if_cancelled();
    }
    if (config_.contains("page_model")) {
        const auto& stage = config_.at("page_model");
        std::array<int, 2> size;
        auto raw = call_model_stage(*models_, stage, image, stage.value("prompt", "OCR:"), &size);
        throw_if_cancelled();
        Json geometry = stage;
        geometry["provider"] = stage.at("adapter");
        const auto space = stage.value("coordinates", "pixel");
        // Block adapters use the same page-space transform as layout adapters.
        // Text-only output always receives the full original page dimensions.
        if (stage.at("adapter") != "page.markdown") {
            if (space == "pixel" && size != std::array<int, 2>{image.width, image.height})
                geometry["coordinates"] = "model_input";
            if (geometry.value("coordinates", "pixel") == "model_input" && !geometry.contains("transform"))
                geometry["image_size"] = size;
        }
        auto regions = decode_page(select_model_response(raw, stage), geometry, image.width, image.height);
        throw_if_cancelled();
        const auto id = stage.value("binding_id", stage.at("model").get<std::string>());
        uint64_t retained = memory::add(512, memory::mul(regions.capacity(), sizeof(Region) + 512));
        for (auto& region : regions) {
            region.model = id;
            if (result_budget) {
                retained = memory::add(retained, box_resident_bytes(region.box));
                retained = memory::add(retained, memory::add(region.text.capacity(), region.raw_text.capacity()));
            }
        }
        if (result_budget) result_budget->retain(retained);
        return Page{number, image.width, image.height, std::move(regions)};
    }
    const auto execution = config_.value("execution", Json::object());
    const auto& layout = config_.at("layout");
    const auto& routes = config_.at("routes");
    const bool record = execution.value("on_error", "fail") == "record";
        auto detect = [&](const Image& original) {
            std::array<int, 2> size;
            const auto prompt = layout.value("prompt", layout.at("provider") == "mineru" ? "\nLayout Detection:" : "");
            auto raw = call_model_stage(*models_, layout, original, prompt, &size);
            const auto& response = select_model_response(raw, layout);
            Json coordinates = layout;
            const auto space = layout.value("coordinates", "pixel");
            if (space == "model_input" && !layout.contains("transform")) coordinates["image_size"] = size;
            if (space != "pixel" || size == std::array<int, 2>{original.width, original.height})
                return parse_layout(response, coordinates, original.width, original.height);
            auto boxes = parse_layout(response, coordinates, size[0], size[1]);
            for (auto& box : boxes)
                map_box_pixels(box, double(original.width) / size[0], double(original.height) / size[1]);
            return boxes;
        };
        auto boxes=postprocess_boxes(detect(image),
            config_.value("postprocess",Json::object()),image,detect);
        if (result_budget) {
            uint64_t retained = memory::add(512, memory::mul(boxes.size(), sizeof(Region) + 512));
            for (const auto& b : boxes) retained = memory::add(retained, box_resident_bytes(b));
            result_budget->retain(retained);
        }
        if (budget) budget->shrink(image.rgb.capacity());
        // The producer owns one reference until all crop tasks have joined.
        // Workers retain only the result, never the source page or its stack.
        struct Completion {
            Page page;
            std::atomic<bool> stop{false};
            std::exception_ptr error;
            std::mutex error_mutex;
            std::atomic<size_t> pending{1};
            std::promise<void> drained;
            std::function<void(Completion&)> publish;
            void finish() {
                if (pending.fetch_sub(1)!=1) return;
                if (publish) publish(*this);
                else drained.set_value();
            }
        };
        auto state=std::make_shared<Completion>();
        auto& page=state->page;
        page.number=number; page.width=image.width; page.height=image.height;
        page.regions.resize(boxes.size());
        auto& stop=state->stop;
        auto& error=state->error;
        auto& error_mutex=state->error_mutex;
        std::atomic<size_t> next{0};
        // On a preparation exception, drain all borrowed result leases before
        // the caller handles the error. Normal async return transfers ownership.
        struct Producer {
            Completion& state;
            bool sealed=false;
            void seal() { sealed=true; state.finish(); }
            ~Producer() {
                if (!sealed) {
                    state.stop=true;
                    seal();
                    state.drained.get_future().wait();
                }
            }
        } producer{*state};
        auto record_error = [state,record,result_budget](size_t i,std::exception_ptr failure) {
            auto& page=state->page;
            auto& stop=state->stop;
            auto& error=state->error;
            auto& error_mutex=state->error_mutex;
            try { std::rethrow_exception(failure); }
            catch (const Cancelled&) {
                std::lock_guard<std::mutex> lock(error_mutex);
                if (!error) error = failure;
                stop = true;
            } catch (const memory::LimitError&) {
                std::lock_guard<std::mutex> lock(error_mutex);
                if (!error) error = failure;
                stop = true;
            } catch (const std::exception& e) {
                if (record) {
                    try {
                        if (result_budget) result_budget->retain(std::char_traits<char>::length(e.what()));
                        page.regions[i].error = e.what();
                    } catch (...) {
                        std::lock_guard<std::mutex> lock(error_mutex);
                        if (!error) error = std::current_exception();
                        stop = true;
                    }
                }
                else { std::lock_guard<std::mutex> lock(error_mutex); if (!error) error = failure; stop = true; }
            } catch (...) {
                std::lock_guard<std::mutex> lock(error_mutex);
                if (!error) error = failure;
                stop = true;
            }
        };
        const auto document=config_.value("document",Json::object());
        const auto detail=document.value("region_render",Json::object());
        const bool local_pdf=detail.value("enabled",false) &&
            (source.extension()==".pdf" || source.extension()==".PDF") &&
            boxes.size()<=detail.value("max_boxes",size_t(8));
        const auto source_bytes=local_pdf?fs::file_size(source):0;
        const std::string wildcard = "*";
        auto work_one = [&](size_t i) {
            CancellationScope box_scope(cancel.get());
            Region& region = page.regions[i];
            try {
                throw_if_cancelled();
                region.box = std::move(boxes[i]);
                const auto& type = routes.contains(region.box.type) ? region.box.type : wildcard;
                const Json* route = nullptr;
                if (routes.contains(type)) route = &routes.at(type);
                else throw std::runtime_error("no route for box type: " + region.box.type);
                const auto action = route->value("action", std::string("recognize"));
                if (action == "skip") return;
                const auto* stages = action == "recognize" ? &recognition_stages_.at(type) : nullptr;
                if (route->value("cropper", std::string("bbox_crop")) == "polygon_mask_crop" &&
                    region.box.polygon.empty() && route->value("crop_fallback", std::string{}) == "bbox_crop")
                    region.box.extensions["omniocr.crop_fallback"] = "bbox_crop";
                int factor=1;
                std::array<int,4> rect_px{};
                if (local_pdf && stages && !route->value("save_crop",false) &&
                    route->value("cropper",std::string("bbox_crop"))=="bbox_crop") {
                    rect_px=image.crop_bounds(region.box.bbox);
                    const int w=rect_px[2]-rect_px[0], h=rect_px[3]-rect_px[1];
                    const auto pixels=uint64_t(w)*h;
                    if ((h<48 || region.box.type=="formula" || region.box.type=="table") &&
                        pixels*4<=detail.value("max_pixels",1003520u) &&
                        pixels*4<=uint64_t(image.width)*image.height) factor=2;
                }
                MemoryLease crop_budget;
                if (budget && *budget) {
                    using namespace memory;
                    const auto cropper = route->value("cropper", std::string("bbox_crop"));
                    Image shape{image.width, image.height, {}};
                    if (cropper == "bbox_crop" || cropper == "polygon_mask_crop") {
                        const auto& rect = cropper == "polygon_mask_crop" && !region.box.polygon.empty() &&
                            region.box.crop_bbox ? *region.box.crop_bbox : region.box.bbox;
                        const auto [x0, y0, x1, y1] = image.crop_bounds(rect);
                        shape.width = (x1 - x0)*factor; shape.height = (y1 - y0)*factor;
                    }
                    if (region.box.rotation == 90 || region.box.rotation == 270)
                        std::swap(shape.width, shape.height);
                    const auto pixels = uint64_t(shape.width) * shape.height;
                    const auto base = mul(pixels, 3);
                    uint64_t scratch = region.box.rotation ? base : 0;
                    if (head || action == "image" || route->value("save_crop", false))
                        scratch = std::max(scratch, add(mul(pixels, 32), 3 * MiB));
                    const bool defer=recognition_pool_ && stages && !scratch && factor==1;
                    if (stages) for (const auto& stage : *stages)
                        scratch = std::max(scratch, stage_workspace(*models_, stage, shape,
                            stage.value("prompt", "Text Recognition:")));
                    if (factor>1) {
                        const auto pdf_base=config_.value("server",Json::object()).value("memory_budget",Json::object())
                            .value("pdf_base_bytes",32*MiB);
                        scratch=std::max(scratch,add(add(pdf_base,mul(source_bytes,2)),mul(pixels,12)));
                    }
                    crop_budget = defer ? budget->reserve_crop(base,scratch)
                                        : budget->reserve(box,add(base,scratch));
                }
                std::optional<Image> hd;
                if (factor>1) hd=render_region(source,document,number,image.width,image.height,rect_px,factor);
                auto crop = hd ? std::move(*hd) : crop_region(image, region.box, *route);
                if (region.box.rotation) crop = crop.rotate(region.box.rotation);
                if (action == "image" || route->value("save_crop", false)) {
                    fs::create_directories(output_dir / "assets");
                    region.asset = "assets/page-" + std::to_string(number) + "-box-" + std::to_string(i) + ".png";
                    const auto bytes = crop.png();
                    std::ofstream out(output_dir / region.asset, std::ios::binary);
                    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
                    if (!out) throw std::runtime_error("cannot write crop asset");
                }
                if (head) {
                    const auto name = "head-crop-" + std::to_string(number) + "-" + std::to_string(i) + ".png";
                    Json info = {{"width",crop.width},{"height",crop.height},{"scale",hd ? factor : 1},
                                 {"cropper",route->value("cropper","bbox_crop")}};
                    if (info["cropper"] == "bbox_crop" || info["cropper"] == "polygon_mask_crop") {
                        const bool mask = info["cropper"] == "polygon_mask_crop" && !region.box.polygon.empty();
                        info["bounds"] = image.crop_bounds(mask && region.box.crop_bbox ?
                                                          *region.box.crop_bbox : region.box.bbox);
                    }
                    if (!region.asset.empty()) info["asset"] = region.asset;
                    else if (head->save(crop, output_dir, name)) info["asset"] = "assets/" + name;
                    if (result_budget) result_budget->retain(json_resident_bytes(info));
                    region.box.extensions["omniocr.head"] = std::move(info);
                }
                if (action == "recognize") {
                    const auto bytes = crop.rgb.size();
                    auto recognize = [this,state,cancel,result_budget,i,stages,owned = std::make_shared<BudgetedCrop>(std::move(crop_budget), std::move(crop))] {
                        CancellationScope recognition_scope(cancel.get());
                        throw_if_cancelled();
                        if (state->stop.load()) throw Cancelled();
                        owned->memory.begin_execution();
                        auto& region = state->page.regions[i];
                        std::string failures;
                        bool recognized = false;
                        for (const auto& stage : *stages) {
                            const auto id = stage.value("binding_id", stage.at("model").get<std::string>());
                            try {
                                auto result = call_model_stage(*models_, stage, owned->image,
                                    stage.value("prompt", "Text Recognition:"), nullptr, region.box.score);
                                throw_if_cancelled();
                                // A candidate is successful only after task-specific adapter decoding.
                                // Malformed model output is handled by the same candidate fallback.
                                auto decoded = decode_recognition(select_model_response(result, stage), stage, region.box.type);
                                if (result_budget) result_budget->retain(memory::add(decoded.text.capacity(), decoded.raw_text.capacity()));
                                region.raw_text = std::move(decoded.raw_text);
                                region.text = std::move(decoded.text);
                                region.model = id;
                                recognized = true;
                                break;
                            } catch (const Cancelled&) { throw; }
                            catch (const memory::LimitError&) { throw; }
                            catch (const std::exception& e) {
                                if (!failures.empty()) failures += "; ";
                                failures += id + ": " + e.what();
                            }
                        }
                        if (!recognized) throw std::runtime_error("all recognition models failed: " + failures);
                    };
                    if (recognition_pool_) {
                        ++state->pending;
                        try {
                            recognition_pool_->submit(bytes,
                                [i, recognize = std::move(recognize), record_error] {
                                    try { recognize(); }
                                    catch (...) { record_error(i, std::current_exception()); throw; }
                                }, [&] { return stop.load(); }, [state] { state->finish(); });
                        } catch (...) { state->finish(); throw; }
                    } else recognize();
                }
            } catch (...) { record_error(i, std::current_exception()); }
        };
        auto work = [&] {
            while (!stop.load() && !cancellation_requested()) {
                const size_t i = next.fetch_add(1);
                if (i >= boxes.size()) break;
                work_one(i);
            }
        };
        const size_t worker_count = std::min(size_t(box_workers), boxes.size());
        // Batch/REST already execute on a bounded page worker. Avoid creating
        // and immediately joining another OS thread for every serial page.
        if (worker_count <= 1) {
            work();
        } else if (submit) {
            // Keep at most worker_count tasks in flight per page. Each task
            // processes one BOX then queues its successor at the tail, which
            // lets other pages take turns without growing the global queue
            // by one task per BOX on very dense pages.
            std::atomic<size_t> outstanding{0};
            std::mutex done_mutex;
            std::condition_variable done;
            std::function<void()> task;
            task = [&] {
                if (!stop.load() && (!cancel || !cancel->load(std::memory_order_relaxed))) {
                    const size_t i = next.fetch_add(1);
                    if (i < boxes.size()) work_one(i);
                }
                if (!stop.load() && (!cancel || !cancel->load(std::memory_order_relaxed)) && next.load() < boxes.size()) {
                    outstanding.fetch_add(1);
                    try { (void)submit(task); }
                    catch (...) {
                        outstanding.fetch_sub(1);
                        stop = true;
                        std::lock_guard<std::mutex> lock(error_mutex);
                        if (!error) error = std::current_exception();
                    }
                }
                {
                    std::lock_guard<std::mutex> guard(done_mutex);
                    if (outstanding.fetch_sub(1) == 1) done.notify_one();
                }
            };
            try {
                for (size_t i = 0; i < worker_count && !stop.load(); ++i) {
                    outstanding.fetch_add(1);
                    try { (void)submit(task); }
                    catch (...) { outstanding.fetch_sub(1); throw; }
                }
            } catch (...) {
                stop = true;
                std::unique_lock<std::mutex> lock(done_mutex);
                done.wait(lock, [&] { return outstanding.load() == 0; });
                throw;
            }
            std::unique_lock<std::mutex> lock(done_mutex);
            done.wait(lock, [&] { return outstanding.load() == 0; });
        } else {
            std::vector<std::thread> threads;
            try { for (size_t i=0;i<worker_count;++i) threads.emplace_back(work); }
            catch (...) { stop=true; for (auto& t:threads) t.join(); throw; }
            for (auto& t:threads) t.join();
        }
        if (prepared) prepared();
        if (complete) {
            state->publish=[this,cancel,output_dir,done=std::move(complete)](Completion& c) {
                CancellationScope scope(cancel.get());
                try {
                    throw_if_cancelled();
                    if (!c.error) finalize_composite_page(c.page,config_.value("postprocess",Json::object()),output_dir);
                } catch (...) { c.error=std::current_exception(); }
                done(std::move(c.page),c.error);
            };
            producer.seal();
            return {};
        }
        producer.seal();
        state->drained.get_future().wait();
        throw_if_cancelled();
        if (error) std::rethrow_exception(error);
        finalize_composite_page(page,config_.value("postprocess",Json::object()),output_dir);
        return std::move(page);
}
Document Pipeline::run(const fs::path& input, const fs::path& output_dir) {
    if (fs::exists(output_dir) && !fs::is_empty(output_dir))
        throw std::runtime_error("output directory must be empty");
    fs::create_directories(output_dir);
    Document doc; doc.source = fs::absolute(input).string();
    const int box_workers = config_.value("execution", Json::object()).value("workers", 4);
    read_document(input, config_.value("document", Json::object()),
        [&](int number, const Image& image) {
            doc.pages.push_back(process_page(number, image, output_dir, box_workers));
        });
    postprocess_document(doc,config_.value("postprocess",Json::object()));
    return doc;
}
} // namespace omniocr
