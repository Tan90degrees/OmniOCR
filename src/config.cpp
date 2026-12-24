#include "endpoint_concurrency.hpp"
#include "omniocr/core.hpp"
#include "admission_aimd.hpp"
#include "resource_gate.hpp"
#include "model_stage.hpp"
#include "http_plugin.hpp"
#include "omniocr/plugins.hpp"
#include <algorithm>
#include <fstream>
#include <cstdint>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <stdexcept>

namespace omniocr {
namespace {
void require(bool ok, const std::string& message) {
    if (!ok) throw std::runtime_error("config: " + message);
}
void positive(const Json& j, const char* key, int fallback, int max) {
    if (!j.contains(key)) {
        require(fallback > 0 && fallback <= max, std::string(key) + " out of range");
        return;
    }
    const auto& value = j.at(key);
    require(value.is_number_integer() || value.is_number_unsigned(),
            std::string(key) + " must be an integer");
    if (value.is_number_unsigned()) {
        require(value.get<uint64_t>() >= 1 && value.get<uint64_t>() <= uint64_t(max),
                std::string(key) + " out of range");
    } else {
        require(value.get<int64_t>() >= 1 && value.get<int64_t>() <= int64_t(max),
                std::string(key) + " out of range");
    }
}
void bounded(const Json& j, const char* key, uint64_t low, uint64_t high) {
    if (!j.contains(key)) return;
    const auto& value = j.at(key);
    require(value.is_number_integer() || value.is_number_unsigned(),
            std::string(key) + " must be an integer");
    if (value.is_number_unsigned())
        require(value.get<uint64_t>() >= low && value.get<uint64_t>() <= high,
                std::string(key) + " out of range");
    else require(value.get<int64_t>() >= 0 && uint64_t(value.get<int64_t>()) >= low &&
                 uint64_t(value.get<int64_t>()) <= high, std::string(key) + " out of range");
}
void validate_aimd(const Json& a) {
    require(a.is_object(), "inference_aimd must be an object");
    for (const auto& [key,v] : a.items()) {
        if (key=="enabled") require(v.is_boolean(), "invalid inference_aimd.enabled");
        else if (key=="backoff_ratio" || key=="min_throughput_gain")
            require(v.is_number(), "invalid inference_aimd ratio");
        else if (key=="window_ms" || key=="cooldown_ms" || key=="settle_ms" || key=="reprobe_ms")
            bounded(a,key.c_str(),key=="settle_ms"?0:1,3600000);
        else if (key=="additive_step" || key=="min_samples" || key=="min_concurrency" ||
                 key=="initial_concurrency" || key=="max_concurrency") bounded(a,key.c_str(),1,100000);
        else require(false,"unknown inference_aimd option: "+key);
    }
}
}
void validate_config(const Json& c) {
    if (c.is_object() && c.contains("version") && c.at("version") == 2) {
        validate_config(normalize_config(c));
        return;
    }
    load_plugins(c);
    require(c.contains("version") && c.at("version").is_number_integer() &&
            c.at("version").get<int64_t>() == 1, "version must be 1");
    const auto& models = c.at("models");
    require(models.is_object() && !models.empty(), "models must be a nonempty object");
    const auto settings=c.value("endpoint_concurrency",Json::object());
    EndpointRules rules(settings);
    if (settings.value("enabled",false)) {
        for (const auto& group:settings.at("groups")) if (group.contains("inference_aimd")) {
            const auto& a=group.at("inference_aimd");
            validate_aimd(a);
            (void)InferenceAimd::Settings(a,group.at("max_concurrent_requests").get<size_t>());
        }
    }
    for (const auto& [id, original] : models.items()) {
        const auto name=rules.group(original);
        Json effective;
        if (!name.empty()) effective=EndpointRules::override_model(original,settings.at("groups").at(name));
        const auto& m=name.empty()?original:effective;
        require(!id.empty(), "empty model ID");
        bounded(m, "memory_workspace_bytes", 0, 1ULL << 40);
        positive(m, "instances", 1, 128);
        positive(m, "max_concurrent_requests", m.value("instances", 1), 128);
        positive(m, "acquire_timeout_ms", 60000, 3600000);
        positive(m, "batch_size", 1, 128);
        bounded(m, "max_inflight_items", 1, 16384);
        for (const auto* key : {"max_batch_pixels", "max_batch_bytes", "max_pending_bytes"})
            bounded(m, key, 1, 1ULL << 40);
        positive(m, "max_pending_requests", 256, 100000);
        const auto batch_size = m.value("batch_size", 1);
        int wait = 5;
        if (m.contains("max_batch_wait_ms")) {
            const auto& value = m.at("max_batch_wait_ms");
            require(value.is_number_integer() || value.is_number_unsigned(),
                    "max_batch_wait_ms must be an integer");
            if (value.is_number_unsigned())
                require(value.get<uint64_t>() <= 1000, "max_batch_wait_ms out of range");
            else require(value.get<int64_t>() >= 0 && value.get<int64_t>() <= 1000,
                         "max_batch_wait_ms out of range");
            wait = value.get<int>();
        }
        const auto overrides = m.value("instance_overrides", Json::array());
        require(overrides.is_array() && overrides.size() <= size_t(m.value("max_concurrent_requests", m.value("instances", 1))),
                "instance_overrides must be an array no longer than max_concurrent_requests");
        bool needs_batch = batch_size > 1;
        int largest_batch = batch_size;
        for (const auto& slot : overrides) {
            require(slot.is_object(), "instance override must be an object");
            for (const auto& [key, value] : slot.items())
                require(key == "batch_size" || key == "max_batch_wait_ms", "unknown instance override: " + key);
            positive(slot, "batch_size", batch_size, 128);
            const auto size = slot.value("batch_size", batch_size);
            const auto window = slot.value("max_batch_wait_ms", wait);
            require(!slot.contains("max_batch_wait_ms") ||
                    (slot.at("max_batch_wait_ms").is_number_integer() || slot.at("max_batch_wait_ms").is_number_unsigned()),
                    "instance max_batch_wait_ms must be an integer");
            require(window >= 0 && window <= 1000, "instance max_batch_wait_ms out of range");
            if (size > 1) require(window < m.value("acquire_timeout_ms", 60000),
                                  "instance max_batch_wait_ms must be less than acquire_timeout_ms");
            needs_batch |= size > 1;
            largest_batch = std::max(largest_batch, size);
        }
        require(m.value("max_pending_requests", 256) >= largest_batch,
                "max_pending_requests must be at least the largest instance batch_size");
        if (batch_size > 1) require(wait < m.value("acquire_timeout_ms", 60000),
                                    "max_batch_wait_ms must be less than acquire_timeout_ms");
        const auto backend = m.at("backend").get<std::string>();
        require(has_backend(backend), "unknown backend plugin " + backend);
        if (m.contains("input_resize")) {
            const auto& resize=m.at("input_resize");
            require(resize.is_object() && !resize.empty(),
                    "input_resize must be a nonempty object: " + id);
            for (const auto& [key,value]:resize.items()) {
                require(key=="max_width" || key=="max_height" || key=="max_pixels" ||
                        key=="min_width" || key=="min_height" || key=="min_pixels" || key=="factor",
                        "unknown input_resize setting: " + key);
                bounded(resize,key.c_str(),1,key=="max_pixels" || key=="min_pixels" ? 200000000 :
                    key=="factor" ? 4096 : 100000);
            }
            const int factor=resize.value("factor",1);
            const int min_w=resize.value("min_width",1),max_w=resize.value("max_width",100000);
            const int min_h=resize.value("min_height",1),max_h=resize.value("max_height",100000);
            const uint64_t min_p=resize.value("min_pixels",uint64_t(0));
            const uint64_t max_p=resize.value("max_pixels",std::numeric_limits<uint64_t>::max());
            require(min_w<=max_w && min_h<=max_h && min_p<=max_p,
                    "conflicting input_resize bounds: " + id);
            const uint64_t lo_w=uint64_t((min_w+factor-1)/factor)*factor;
            const uint64_t lo_h=uint64_t((min_h+factor-1)/factor)*factor;
            const uint64_t hi_w=uint64_t(max_w/factor)*factor;
            const uint64_t hi_h=uint64_t(max_h/factor)*factor;
            require(lo_w<=hi_w && lo_h<=hi_h && lo_w*lo_h<=max_p && hi_w*hi_h>=min_p,
                    "infeasible input_resize bounds: " + id);
        }
        if (m.contains("inference_aimd")) {
            const auto& a = m.at("inference_aimd");
            validate_aimd(a);
            auto cap=m.value("max_concurrent_requests",m.value("instances",1));
            auto visual=m.value("vllm_visual_scheduler",Json::object());
            if (visual.value("enabled",false)) cap=std::min(cap,visual.value("max_num_seqs",cap));
            if (InferenceAimd::Settings(a,cap).enabled)
                require((backend=="vllm" || backend=="http_json" || backend=="http_multipart") &&
                    !m.value("adaptive_concurrency",Json::object()).value("enabled",false),
                    "inference_aimd requires HTTP without adaptive_concurrency");
        }
        if (m.contains("adaptive_concurrency")) {
            const auto& adaptive = m.at("adaptive_concurrency");
            require(adaptive.is_object(), "adaptive_concurrency must be an object");
            const std::set<std::string> fields = {"enabled", "min_concurrency", "initial_concurrency",
                "window_ms", "min_samples", "cooldown_ms", "latency_target_ms",
                "latency_guard_ratio", "latency_guard_windows", "token_budget",
                "min_token_budget", "initial_token_budget", "slow_start_gain",
                "probe_gain", "probe_step", "backoff_ratio",
                "image_pixels_per_token", "expected_output_tokens"};
            for (const auto& [key, value] : adaptive.items())
                require(fields.count(key) != 0, "unknown adaptive_concurrency setting: " + key);
            if (adaptive.contains("enabled"))
                require(adaptive.at("enabled").is_boolean(), "adaptive_concurrency.enabled must be boolean");
            bounded(adaptive, "min_concurrency", 1, 128);
            bounded(adaptive, "initial_concurrency", 1, 128);
            bounded(adaptive, "window_ms", 100, 60000);
            bounded(adaptive, "min_samples", 1, 10000);
            bounded(adaptive, "cooldown_ms", 0, 60000);
            bounded(adaptive, "latency_target_ms", 0, 3600000);
            bounded(adaptive, "latency_guard_windows", 1, 100);
            if (adaptive.contains("latency_guard_ratio")) {
                const auto& ratio = adaptive.at("latency_guard_ratio");
                require(ratio.is_number() && std::isfinite(ratio.get<double>()) &&
                        (ratio.get<double>() == 0 || (ratio.get<double>() >= 1.1 && ratio.get<double>() <= 100)),
                        "latency_guard_ratio must be 0 or between 1.1 and 100");
            }
            bounded(adaptive, "token_budget", 1, 1000000000);
            bounded(adaptive, "min_token_budget", 1, 1000000000);
            bounded(adaptive, "initial_token_budget", 1, 1000000000);
            for (const char* key : {"slow_start_gain", "probe_gain", "probe_step", "backoff_ratio"}) {
                if (!adaptive.contains(key)) continue;
                const auto& value = adaptive.at(key);
                require(value.is_number() && std::isfinite(value.get<double>()) &&
                        value.get<double>() > 0 && value.get<double>() < 1,
                        std::string(key) + " must be between 0 and 1");
            }
            bounded(adaptive, "image_pixels_per_token", 1, 1000000);
            bounded(adaptive, "expected_output_tokens", 1, 1000000);
            if (adaptive.value("enabled", false)) {
                require(backend == "vllm", "adaptive_concurrency requires vllm backend");
                require(!needs_batch && overrides.empty(),
                        "adaptive_concurrency requires batch_size 1 without instance_overrides");
                const int ceiling = m.value("max_concurrent_requests", m.value("instances", 1));
                const int minimum = adaptive.value("min_concurrency", 1);
                const int initial = adaptive.value("initial_concurrency", std::min(4, ceiling));
                require(minimum <= initial && initial <= ceiling,
                        "adaptive_concurrency requires min <= initial <= max_concurrent_requests");
                const int budget = adaptive.value("token_budget", 32768);
                const int floor = adaptive.value("min_token_budget", int(std::max<int64_t>(1,
                    int64_t(budget) * minimum / ceiling)));
                const int starting = adaptive.value("initial_token_budget", int(std::max<int64_t>(floor,
                    int64_t(budget) * initial / ceiling)));
                require(floor <= starting && starting <= budget,
                        "adaptive_concurrency requires min_token_budget <= initial_token_budget <= token_budget");
            }
        }
        if (m.contains("vllm_visual_scheduler")) {
            const auto& s = m.at("vllm_visual_scheduler");
            require(s.is_object(), "vllm_visual_scheduler must be an object");
            const std::set<std::string> fields = {"enabled", "max_num_seqs", "max_model_len",
                "max_num_batched_tokens", "cudagraph_capture_sizes", "visual_pixels_per_token",
                "visual_token_overhead", "max_visual_tokens", "prompt_token_overhead",
                "expected_output_tokens", "bucket_edges", "max_wait_ms",
                "bucket_mode", "bucket_scan_limit", "max_bucket_bypasses"};
            for (const auto& [key, value] : s.items())
                require(fields.count(key) != 0, "unknown vllm_visual_scheduler setting: " + key);
            if (s.contains("enabled")) require(s.at("enabled").is_boolean(),
                "vllm_visual_scheduler.enabled must be boolean");
            bounded(s, "max_num_seqs", 1, 1000000);
            bounded(s, "max_model_len", 1, 1000000000);
            bounded(s, "max_num_batched_tokens", 1, 1000000000);
            bounded(s, "visual_pixels_per_token", 1, 1000000000);
            bounded(s, "visual_token_overhead", 0, 1000000000);
            bounded(s, "max_visual_tokens", 1, 1000000000);
            bounded(s, "prompt_token_overhead", 0, 1000000000);
            bounded(s, "expected_output_tokens", 1, 1000000000);
            bounded(s, "max_wait_ms", 0, 1000);
            bounded(s, "bucket_scan_limit", 1, 4096);
            bounded(s, "max_bucket_bypasses", 0, 128);
            if (s.contains("bucket_mode"))
                require(s.at("bucket_mode").is_string() &&
                    (s.at("bucket_mode") == "adaptive" || s.at("bucket_mode") == "static"),
                    "bucket_mode must be adaptive or static");
            for (const char* field : {"bucket_edges", "cudagraph_capture_sizes"}) {
                const bool required = s.value("enabled", false) &&
                    (std::string(field) == "cudagraph_capture_sizes" ||
                     s.value("bucket_mode", std::string("adaptive")) == "static");
                if (!s.contains(field) && !required) continue;
                require(s.contains(field) && s.at(field).is_array() &&
                    (std::string(field) != "bucket_edges" || !s.at(field).empty()) &&
                    s.at(field).size() <= 128, std::string(field) + " must be an array of at most 128 integers (bucket_edges nonempty)");
                int64_t previous = 0;
                for (const auto& value : s.at(field)) {
                    require(value.is_number_integer() || value.is_number_unsigned(),
                        std::string(field) + " must contain integers");
                    const auto item = value.get<int64_t>();
                    require(item > previous && item <= 1000000000,
                        std::string(field) + " must be positive and strictly increasing");
                    previous = item;
                }
            }
            if (s.value("enabled", false)) {
                require(backend == "vllm" && !needs_batch && overrides.empty(),
                    "visual scheduler requires vllm, batch_size 1 and no instance_overrides");
                require(!m.value("adaptive_concurrency", Json::object()).value("enabled", false),
                    "visual scheduler and adaptive_concurrency cannot both be enabled");
                for (const char* key : {"max_num_seqs", "max_model_len", "max_num_batched_tokens", "visual_pixels_per_token"})
                    require(s.contains(key), std::string("missing vllm_visual_scheduler.") + key);
                require(s.at("cudagraph_capture_sizes").empty() ||
                    s.at("cudagraph_capture_sizes").back().get<int64_t>() <= s.at("max_num_seqs").get<int64_t>(),
                    "capture sizes must not exceed max_num_seqs");
                require(s.value("max_wait_ms", 2) < m.value("acquire_timeout_ms", 60000),
                    "max_wait_ms must be less than acquire_timeout_ms");
            }
        }
        if (m.contains("request_plugin")) {
            require(backend == "http_json", "request_plugin requires http_json");
            const auto name = m.at("request_plugin").get<std::string>();
            require(has_http_plugin(name, false), "unknown HTTP request plugin: " + name);
            require(!needs_batch || has_http_plugin(name, true), "batch HTTP request plugin requires ABI v2");
            require(!m.contains("plugin_options") || m.at("plugin_options").is_object(),
                    "plugin_options must be an object");
        }
        if (backend == "vllm" || backend == "http_json" || backend == "http_multipart") {
            const auto url = m.at("endpoint").get<std::string>();
            require(url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0, "endpoint must be an HTTP(S) URL");
            positive(m, "timeout_seconds", 120, 3600);
            positive(m, "connect_timeout_seconds", 10, 3600);
            positive(m, "max_response_bytes", 16777216, 268435456);
            if (backend == "vllm") require(!m.at("model").get<std::string>().empty(), "missing served model name");
            if (backend == "vllm") require(!needs_batch,
                "vLLM chat API has no native batch request; configure batching in vLLM serving instead");
            if (m.contains("response_format"))
                require(backend != "vllm" && (m.at("response_format") == "json" || m.at("response_format") == "text"),
                    "response_format requires http_json or http_multipart and json or text");
            if (backend == "http_multipart") {
                require(!needs_batch && !m.contains("batch_endpoint"), "http_multipart supports single requests only");
                const auto allowed_name = [](const std::string& field) {
                    return !field.empty() && field.size() <= 128 &&
                        field.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.-") == std::string::npos;
                };
                const auto file = m.value("image_field", "file");
                require(allowed_name(file), "invalid multipart image_field");
                const auto fields = m.value("form_fields", Json::object());
                require(fields.is_object(), "multipart form_fields must be an object");
                if (m.contains("prompt_field")) {
                    const auto field = m.at("prompt_field").get<std::string>();
                    require(allowed_name(field) && field != file && !fields.contains(field),
                        "invalid or duplicate multipart prompt_field");
                }
                for (const auto& [key, value] : fields.items())
                    require(allowed_name(key) && key != file && value.is_primitive(), "invalid multipart form field: " + key);
            }
            if (backend == "http_json" && needs_batch && m.contains("parameters"))
                require(m.at("parameters").is_object(), "batch parameters must be an object");
            if (backend == "http_json" && m.contains("batch_endpoint")) {
                const auto endpoint = m.at("batch_endpoint").get<std::string>();
                require(endpoint.rfind("http://", 0) == 0 || endpoint.rfind("https://", 0) == 0,
                        "batch_endpoint must be an HTTP(S) URL");
            }
        }
        if (backend == "onnx" || backend == "acl") {
            require(!m.at("path").get<std::string>().empty(), "missing model path");
            auto decoder = m.at("decoder").at("type").get<std::string>();
            require(decoder == "ctc" || decoder == "paddle_layout" || decoder == "pp_doclayout_v4",
                    "unsupported tensor decoder");
            if (decoder == "pp_doclayout_v4") {
                const auto& d = m.at("decoder");
                if (d.contains("output_indices")) {
                    const auto& slots = d.at("output_indices");
                    require(slots.is_array() && slots.size() == 5, "V4 requires five output_indices");
                    std::set<size_t> used;
                    for (const auto& slot : slots)
                        require(slot.is_number_integer() && slot >= 0 && used.insert(slot.get<size_t>()).second,
                                "invalid or duplicate V4 output index");
                }
                require(!d.contains("layout_nms") || d.at("layout_nms").is_boolean(), "invalid V4 layout_nms");
                const auto threshold = m.at("decoder").value("score_threshold", .5);
                require(threshold >= 0 && threshold <= 1, "invalid V4 score threshold");
                require(m.at("preprocess").at("width") == 800 && m.at("preprocess").at("height") == 800,
                        "PP-DocLayoutV4 requires 800x800");
            }
            positive(m.at("preprocess"), "width", 0, 8192);
            positive(m.at("preprocess"), "height", 0, 8192);
            const auto& inputs = m.at("inputs");
            require(inputs.is_array() && !inputs.empty(), "inputs must be a nonempty array");
            std::set<std::string> names;
            for (const auto& input : inputs) {
                require(names.insert(input.at("name").get<std::string>()).second, "duplicate input name");
                require(std::set<std::string>{"image", "original_shape", "scale_factor", "constant"}.count(input.at("source").get<std::string>()), "unknown tensor input source");
            }
            if (backend == "acl") {
                if (m.contains("acl_async_stream"))
                    require(m.at("acl_async_stream").is_boolean(), "acl_async_stream must be boolean");
                const auto ids = m.value("device_ids", std::vector<int>{0});
                require(!ids.empty(), "device_ids cannot be empty");
                for (int device : ids) require(device >= 0, "negative device ID");
            }
        }
    }
    const bool single_stage = c.contains("page_model");
    if (single_stage) {
        require(!c.contains("layout") && !c.contains("routes"), "single-stage page_model cannot contain layout or routes");
        const auto& stage = c.at("page_model");
        validate_model_stage(stage);
        require(models.contains(stage.at("model").get<std::string>()), "unknown page model");
        require(has_page_adapter(stage.at("adapter").get<std::string>()), "unknown page adapter");
        const auto coordinates = stage.value("coordinates", "pixel");
        require(coordinates == "pixel" || coordinates == "normalized" || coordinates == "model_input",
                "invalid page coordinates");
        require(!stage.contains("image_size") && !stage.contains("transform"),
                "page_model uses preprocess.resize and automatic coordinate mapping");
        const auto threshold = stage.value("score_threshold", 0.);
        require(threshold >= 0 && threshold <= 1, "page score_threshold must be in [0,1]");
        positive(stage, "max_boxes", 2000, 100000);
    } else {
        const auto& layout = c.at("layout");
        validate_model_stage(layout);
        const auto threshold = layout.value("score_threshold", 0.0);
        require(threshold >= 0 && threshold <= 1, "layout score_threshold must be in [0,1]");
        require(models.contains(layout.at("model").get<std::string>()), "unknown layout model");
        const auto provider = layout.at("provider").get<std::string>();
        const auto adapter = layout.value("adapter", provider);
        const auto& executor = models.at(layout.at("model").get<std::string>());
        if (executor.contains("decoder") && executor.at("decoder").is_object() &&
            executor.at("decoder").value("type", "") == "pp_doclayout_v4")
            require(adapter == "paddle.doclayout_v4" && layout.value("coordinates", "pixel") == "pixel" &&
                    !executor.contains("input_resize") && !layout.contains("preprocess"),
                    "V4 requires paddle.doclayout_v4 in page pixels without extra resizing");
        require(has_layout_adapter(adapter), "unknown layout adapter " + adapter);
        const auto coordinates = layout.value("coordinates", std::string("pixel"));
        require(coordinates == "pixel" || coordinates == "normalized" ||
                (adapter == "paddle.doclayout_v3.http" && coordinates == "model_input"), "invalid coordinates");
        positive(layout, "max_boxes", 2000, 100000);
        if (layout.contains("image_size")) {
            auto size = layout.at("image_size").get<std::vector<int>>();
            require(size.size() == 2 && size[0] > 0 && size[1] > 0 && size[0] <= 8192 && size[1] <= 8192, "invalid layout image_size");
            require(provider == "mineru" || (adapter == "paddle.doclayout_v3.http" && coordinates == "model_input"),
                    "layout image_size requires MinerU or V3 model_input coordinates");
        }
        if (layout.contains("transform")) {
            require(!models.at(layout.at("model").get<std::string>()).contains("input_resize"),
                    "layout explicit transform cannot be combined with model input_resize");
            require(adapter == "paddle.doclayout_v3.http" && coordinates == "model_input" &&
                    layout.contains("image_size"),
                    "explicit transform requires V3 model_input and image_size");
            const auto& transform=layout.at("transform");
            require(transform.is_object() && transform.contains("matrix") &&
                    transform.at("matrix").is_array() && transform.at("matrix").size()==9,
                    "transform.matrix must have 9 numbers");
            for (const auto& value:transform.at("matrix"))
                require(value.is_number() && std::isfinite(value.get<double>()),
                        "transform.matrix contains invalid value");
        }
    }
    const auto post=c.value("postprocess",Json::object());
    require(post.is_object(),"postprocess must be an object");
    auto ratio=[&](const Json& section,const char* key,double low,double high) {
        if (!section.contains(key)) return;
        const auto& value=section.at(key);
        require(value.is_number() && std::isfinite(value.get<double>()) &&
                value.get<double>()>=low && value.get<double>()<=high,
                std::string("postprocess.")+key+" out of range");
    };
    const std::map<std::string,std::set<std::string>> allowed={
        {"low_score",{"enabled","threshold"}},
        {"header_footer",{"enabled","types"}},
        {"overlap",{"enabled","iou_threshold","score_margin","label_priority"}},
        {"composite",{"enabled","outer_types","expand_inner_types","containment_threshold",
                      "retain_min_score","max_recovered_boxes","inspect_inner_text",
                      "expand_if_uncovered_text","min_inner_text_chars"}},
        {"cross_page_tables",{"enabled","edge_margin_ratio","x_overlap_threshold","require_header_match"}}};
    for (const auto& [name,section]:post.items()) {
        require(allowed.count(name)>0 && section.is_object(),"unknown or invalid postprocess section: "+name);
        for (const auto& [key,value]:section.items()) {
            require(allowed.at(name).count(key)>0,"unknown postprocess setting: "+name+"."+key);
            if (key=="enabled" || key=="require_header_match" || key=="inspect_inner_text" ||
                key=="expand_if_uncovered_text")
                require(value.is_boolean(),"postprocess "+key+" must be boolean");
            if (key=="types" || key=="label_priority" || key=="outer_types" || key=="expand_inner_types") {
                require(value.is_array(),"postprocess "+key+" must be an array");
                std::set<std::string> seen;
                for (const auto& item:value)
                    require(item.is_string() && !item.get<std::string>().empty() &&
                            seen.insert(item.get<std::string>()).second,
                            "postprocess "+key+" requires unique nonempty strings");
            }
        }
        for (const char* key:{"threshold","iou_threshold","score_margin","containment_threshold",
                              "retain_min_score","x_overlap_threshold"}) ratio(section,key,0,1);
        ratio(section,"edge_margin_ratio",0,0.5);
        bounded(section,"max_recovered_boxes",1,1000);
        bounded(section,"min_inner_text_chars",1,1000);
    }
    if (!single_stage) {
        const auto& routes = c.at("routes");
        require(routes.is_object() && !routes.empty(), "routes must be a nonempty object");
        for (const auto& [type, route] : routes.items()) {
            validate_model_stage(route);
            if (route.contains("cropper")) {
                const auto cropper = route.at("cropper").get<std::string>();
                require(has_crop_adapter(cropper), "unknown cropper " + cropper);
                if (route.contains("crop_fallback"))
                    require(cropper == "polygon_mask_crop" &&
                            route.at("crop_fallback") == "bbox_crop", "invalid crop_fallback");
                if (route.contains("mask_background")) {
                    const auto& color = route.at("mask_background");
                    require(color.is_number_integer() || color.is_number_unsigned(),
                            "mask_background must be an integer");
                    if (color.is_number_unsigned())
                        require(color.get<uint64_t>() <= 255, "mask_background out of range");
                    else require(color.get<int64_t>() >= 0 && color.get<int64_t>() <= 255,
                                 "mask_background out of range");
                }
            }
            if (route.contains("adapter"))
                require(has_recognition_adapter(route.at("adapter").get<std::string>()),
                        "unknown recognition adapter");
            auto action = route.value("action", std::string("recognize"));
            require(action == "recognize" || action == "skip" || action == "image", "invalid route action");
            if (action == "recognize") {
                const bool single = route.contains("model"), multiple = route.contains("models"),
                           bound = route.contains("candidates");
                require(int(single) + int(multiple) + int(bound) == 1,
                    "recognition route must specify a model or a list of candidates for " + type);
                if (single) {
                    require(models.contains(route.at("model").get<std::string>()), "unknown route model for " + type);
                } else if (bound) {
                    const auto& choices = route.at("candidates");
                    require(choices.is_array() && !choices.empty(), "route candidates must be a nonempty array");
                    std::set<std::string> seen;
                    for (const auto& choice : choices) {
                        validate_model_stage(choice);
                        require(models.contains(choice.at("model").get<std::string>()), "unknown candidate executor");
                        require(has_recognition_adapter(choice.at("adapter").get<std::string>()),
                            "unknown candidate recognition adapter");
                        require(seen.insert(choice.at("binding_id").get<std::string>()).second, "duplicate route binding");
                    }
                } else {
                    const auto& choices = route.at("models");
                    require(choices.is_array() && !choices.empty(), "models must be a nonempty array for " + type);
                    std::set<std::string> seen;
                    for (const auto& choice : choices) {
                        require(choice.is_string(), "route model IDs must be strings for " + type);
                        const auto id = choice.get<std::string>();
                        require(models.contains(id), "unknown route model " + id + " for " + type);
                        require(seen.insert(id).second, "duplicate route model " + id + " for " + type);
                    }
                }
            }
        }
    }
    const auto output = c.value("output", Json::object());
    require(output.is_object(), "output must be an object");
    if (output.contains("schema_version")) {
        const auto& schema=output.at("schema_version");
        require(schema.is_number_integer() &&
                (schema.get<int64_t>()==1 || schema.get<int64_t>()==2),
                "output.schema_version must be integer 1 or 2");
    }
    const auto exec = c.value("execution", Json::object());
    require(exec.is_object(), "execution must be an object");
    for (const auto& [key, value] : exec.items())
        require(std::set<std::string>{"workers", "page_workers", "box_workers", "document_workers",
                                      "max_queued_pages", "on_error", "async_recognition"}.count(key), "unknown execution setting: " + key);
    positive(exec, "workers", 4, 128);
    positive(exec, "page_workers", exec.value("workers", 4), 128);
    positive(exec, "box_workers", 1, 128);
    positive(exec, "document_workers", 2, 32);
    positive(exec, "max_queued_pages", 2, 256);
    if (exec.contains("async_recognition")) {
        const auto& settings = exec.at("async_recognition");
        require(settings.is_object(), "async_recognition must be an object");
        for (const auto& [key, value] : settings.items())
            require(std::set<std::string>{"enabled", "workers", "max_requests", "max_bytes",
                                          "enqueue_timeout_ms"}.count(key),
                    "unknown async_recognition setting: " + key);
        if (settings.contains("enabled"))
            require(settings.at("enabled").is_boolean(), "async_recognition.enabled must be boolean");
        bounded(settings, "workers", 1, 256);
        bounded(settings, "max_requests", 1, 1000000);
        bounded(settings, "max_bytes", 1, 1ULL << 40);
        bounded(settings, "enqueue_timeout_ms", 1, 3600000);
    }
    require(exec.value("on_error", "fail") == "fail" || exec.value("on_error", "fail") == "record", "invalid on_error");
    const auto server = c.value("server", Json::object());
    require(server.is_object(), "server must be an object");
    for (const auto& [key, value] : server.items())
        require(std::set<std::string>{"data_dir", "allowed_input_root", "host", "port", "api_key_env",
                                      "max_upload_bytes", "max_jobs", "max_active_jobs",
                                      "max_inflight_upload_bytes", "max_queued_page_bytes", "http_connections",
                                      "connection_timeout_seconds", "max_result_bytes", "max_asset_bytes", "memory_budget", "admission_aimd", "resource_admission", "stream_results", "fair_pages", "job_lease", "allocator", "allow_head"}.count(key),
                "unknown server setting: " + key);
    for (const auto* key : {"data_dir", "allowed_input_root", "api_key_env"})
        if (server.contains(key)) require(server.at(key).is_string() &&
            !server.at(key).get<std::string>().empty(), std::string("server.") + key + " must be a nonempty string");
    if (server.contains("host")) require(server.at("host").is_string() &&
        (server.at("host") == "127.0.0.1" || server.at("host") == "0.0.0.0"),
        "server.host must be 127.0.0.1 or 0.0.0.0");
    bounded(server, "port", 1, 65535);
    bounded(server, "max_upload_bytes", 1, 512ULL * 1024 * 1024);
    bounded(server, "max_jobs", 1, 100000);
    bounded(server, "max_active_jobs", 1, 100000);
    bounded(server, "max_inflight_upload_bytes", 1, 1ULL << 40);
    bounded(server, "max_queued_page_bytes", 1, 1ULL << 40);
    bounded(server, "http_connections", 16, 1024);
    bounded(server, "connection_timeout_seconds", 1, 3600);
    bounded(server, "max_result_bytes", 1, 1ULL << 40);
    bounded(server, "max_asset_bytes", 1, 1ULL << 40);
    if (server.contains("allocator")) {
        const auto& a=server.at("allocator");
        require(a.is_object(),"server.allocator must be an object");
        for (const auto& [key,v]:a.items()) {
            if (key=="image_cache_bytes") bounded(a,"image_cache_bytes",0,1ULL<<40);
            else if (key=="dynamic_reclaim") require(v.is_boolean(),"invalid dynamic_reclaim");
            else if (key=="high_ratio" || key=="critical_ratio" || key=="recover_ratio")
                require(v.is_number(),"invalid allocator ratio");
            else require(false,"unknown allocator option: "+key);
        }
        const double high=a.value("high_ratio",.80), recover=a.value("recover_ratio",.70);
        const double critical=a.value("critical_ratio",.90);
        require(0<recover && recover<high && high<critical && critical<=1,"invalid allocator watermarks");
    }
    if (server.contains("job_lease")) {
        const auto& lease = server.at("job_lease");
        require(lease.is_object(), "server.job_lease must be an object");
        for (const auto& [key, value] : lease.items()) {
            if (key == "timeout_seconds") bounded(lease, "timeout_seconds", 1, 86400);
            else if (key == "enabled" || key == "renew_on_poll" || key == "cancel_on_expire")
                require(value.is_boolean(), "job_lease." + key + " must be boolean");
            else require(false, "unknown job_lease setting: " + key);
        }
    }
    for (auto k : {"stream_results","fair_pages","allow_head"})
        if (server.contains(k)) require(server.at(k).is_boolean(), "invalid server feature flag");
    require(!server.contains("admission_aimd") || !server.contains("resource_admission"), "duplicate admission settings");
    if (server.contains("admission_aimd") || server.contains("resource_admission")) {
        const auto& aimd = server.at(server.contains("resource_admission")?"resource_admission":"admission_aimd");
        require(aimd.is_object(), "server.admission_aimd must be an object");
        const std::set<std::string> counts{"min_concurrency", "initial_concurrency", "max_concurrency",
            "additive_step", "min_samples"};
        const std::set<std::string> timings{"window_ms", "sample_interval_ms", "settle_ms", "reprobe_ms", "cooldown_ms"};
        const std::set<std::string> ratios{"min_throughput_gain", "backoff_ratio",
            "memory_high_ratio", "memory_recover_ratio", "memory_stop_ratio"};
        for (const auto& [key, value] : aimd.items()) {
            if (key=="cpu_cores") bounded(aimd,"cpu_cores",1,65536);
            else if (counts.count(key)) bounded(aimd, key.c_str(), 1, 100000);
            else if (timings.count(key)) bounded(aimd, key.c_str(), key == "settle_ms" ? 0 : 50, 3600000);
            else if (ratios.count(key)) require(value.is_number(), "admission_aimd." + key + " must be numeric");
            else if (key == "enabled") require(value.is_boolean(), "admission_aimd.enabled must be boolean");
            else if (key == "cgroup_memory_path")
                require(value.is_string() && fs::path(value.get<std::string>()).is_absolute(),
                    "admission_aimd.cgroup_memory_path must be an absolute path");
            else require(false, "unknown admission_aimd setting: " + key);
        }
        (void)ResourceGate(aimd, server.value("max_active_jobs", size_t(64)));
    }
    if (server.contains("memory_budget")) {
        const auto& budget = server.at("memory_budget");
        require(budget.is_object(), "server.memory_budget must be an object");
        const std::set<std::string> bytes{"input_bytes", "page_bytes", "box_bytes", "result_bytes",
            "finalize_bytes", "max_result_bytes_per_file", "max_page_bytes_per_file", "max_box_bytes_per_file",
            "conversion_base_bytes", "pdf_base_bytes"};
        for (const auto& [key, value] : budget.items())
            require(bytes.count(key) || key == "enabled" || key == "wait_timeout_ms" ||
                key == "max_pages_per_file" || key == "max_boxes_per_file" ||
                key == "conversion_expansion_multiplier", "unknown memory budget setting: " + key);
        for (const auto& key : bytes) bounded(budget, key.c_str(), 1, 1ULL << 40);
        if (budget.contains("enabled")) require(budget.at("enabled").is_boolean(), "memory_budget.enabled must be boolean");
        bounded(budget, "wait_timeout_ms", 1, 3600000);
        bounded(budget, "max_pages_per_file", 1, 384);
        bounded(budget, "max_boxes_per_file", 1, 1000000);
        bounded(budget, "conversion_expansion_multiplier", 1, 128);
    }
    const auto doc = c.value("document", Json::object());
    if (doc.contains("shared_frames")) require(doc.at("shared_frames").is_boolean(),"invalid shared_frames");
    for (auto name:{"adaptive_render","region_render"}) if (doc.contains(name)) {
        const auto& render=doc.at(name);
        require(render.is_object(),"invalid render options");
        if (render.contains("enabled")) require(render.at("enabled").is_boolean(),"invalid render switch");
        bounded(render,"min_dpi",1,1200);
        bounded(render,"max_dpi",1,1200);
        bounded(render,"max_boxes",1,256);
        bounded(render,"max_pixels",1,200000000);
        bounded(render,"min_long_edge",1,14142);
        require(render.value("min_dpi",1)<=doc.value("dpi",150) &&
                render.value("max_dpi",1200)>=doc.value("dpi",150),"invalid render DPI range");
    }
    positive(doc, "pdfium_workers", 4, 32);
    positive(doc, "pdfium_max_documents", 256, 100000);
    positive(doc, "dpi", 150, 1200);
    positive(doc, "max_pages", 1000, 100000);
    positive(doc, "timeout_seconds", 120, 3600);
    positive(doc, "max_pixels", 40000000, 200000000);
    const auto image_limits = doc.value("image_limits", Json::object());
    require(image_limits.is_object(), "document.image_limits must be an object");
    for (const auto& [key, value] : image_limits.items()) {
        require(key == "max_width" || key == "max_height" || key == "max_pixels",
                "unknown document.image_limits setting: " + key);
        bounded(image_limits, key.c_str(), 1, key == "max_pixels" ? 200000000 : 100000);
    }
    positive(doc, "max_csv_bytes", 16777216, 268435456);
    const auto delimiter = doc.value("csv_delimiter", std::string(","));
    require(delimiter == "," || delimiter == ";" || delimiter == "\t" || delimiter == "|",
            "csv_delimiter must be comma, semicolon, tab or pipe");
    for (const auto* key : {"soffice", "ebook_convert", "ofd_converter"}) {
        if (doc.contains(key)) {
            require(doc.at(key).is_string(), std::string(key) + " must be an executable path");
            const auto executable = doc.at(key).get<std::string>();
            require(!executable.empty() && executable.find('\0') == std::string::npos,
                    std::string(key) + " must be a nonempty executable path without NUL");
        }
    }
}
Json load_config(const fs::path& path) {
    std::ifstream in(path);
    if (!in) throw std::runtime_error("cannot open config: " + path.string());
    Json c; in >> c;
    if (c.contains("plugins")) for (auto& plugin : c["plugins"]) {
        if (plugin.contains("library")) plugin["library"] =
            fs::absolute(path.parent_path() / plugin["library"].get<std::string>()).string();
    }
    c = normalize_config(c);
    validate_config(c);
    if (c.contains("server"))
        for (const char* key : {"data_dir", "allowed_input_root"})
            if (c["server"].contains(key)) c["server"][key] =
                fs::absolute(path.parent_path() / c["server"][key].get<std::string>()).string();
    // Model assets are resolved relative to the config, never the process cwd.
    for (auto& m : c["models"]) {
        if (m.contains("path")) m["path"] = fs::absolute(path.parent_path() / m["path"].get<std::string>()).string();
        if (m.contains("decoder") && m["decoder"].contains("dictionary"))
            m["decoder"]["dictionary"] = fs::absolute(path.parent_path() / m["decoder"]["dictionary"].get<std::string>()).string();
    }
    return c;
}
} // namespace omniocr
