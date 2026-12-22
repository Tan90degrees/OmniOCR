#include "omniocr/core.hpp"
#include <stdexcept>

namespace omniocr {
// v2 is a declarative view of the same per-executor model pools. We normalize
// once, before any model is constructed, so CLI/batch/REST use one scheduler.
Json normalize_config(const Json& config) {
    if (!config.is_object() || !config.contains("version") || config.at("version") != 2)
        return config;
    const auto& executors=config.at("executors");
    const auto& bindings=config.at("models");
    const auto& pipeline=config.at("pipeline");
    if (!executors.is_object() || executors.empty() ||
        !bindings.is_object() || bindings.empty() || !pipeline.is_object())
        throw std::runtime_error("config v2 needs nonempty executors, models and pipeline");
    Json normalized={{"version",1},{"models",Json::object()}};
    if (config.contains("endpoint_concurrency")) normalized["endpoint_concurrency"]=config.at("endpoint_concurrency");
    if (config.contains("plugins")) normalized["plugins"]=config.at("plugins");
    if (config.contains("execution")) normalized["execution"]=config.at("execution");
    if (config.contains("server")) normalized["server"]=config.at("server");
    if (config.contains("document")) normalized["document"]=config.at("document");
    if (config.contains("output")) normalized["output"]=config.at("output");
    if (config.contains("postprocess")) normalized["postprocess"]=config.at("postprocess");
    for (const auto& [id, executor] : executors.items()) {
        Json m=executor;
        if (!m.is_object()) throw std::runtime_error("config v2 executor must be an object: "+id);
        if (m.contains("max_inflight")) {
            if (m.contains("instances")) throw std::runtime_error("v2 executor sets both max_inflight and instances");
            m["instances"]=m.at("max_inflight");
            m.erase("max_inflight");
        }
        if (m.contains("served_model")) {
            m["model"]=m.at("served_model");
            m.erase("served_model");
        }
        if (m.value("backend",std::string{})=="openai_chat") m["backend"]="vllm";
        normalized["models"][id]=std::move(m);
    }
    auto binding=[&](const std::string& id) -> const Json& {
        if (!bindings.contains(id)) throw std::runtime_error("unknown v2 model binding: "+id);
        const auto& entry=bindings.at(id);
        if (!entry.is_object() || !entry.contains("executor") || !entry.contains("adapter"))
            throw std::runtime_error("v2 model binding needs adapter and executor: "+id);
        const auto executor=entry.at("executor").get<std::string>();
        if (!normalized["models"].contains(executor))
            throw std::runtime_error("unknown v2 executor: "+executor);
        return entry;
    };
    auto apply_binding = [](Json& stage, const Json& model) {
        // Stage overrides can specialize a reusable model binding.
        for (const auto* key : {"adapter", "preprocess", "prompt", "response_path"}) {
            if (!stage.contains(key) && model.contains(key)) stage[key] = model.at(key);
        }
    };
    const auto mode = pipeline.value("mode", pipeline.contains("page") ? std::string("single_stage") : std::string("two_stage"));
    if (mode == "single_stage") {
        if (pipeline.contains("layout") || pipeline.contains("routes"))
            throw std::runtime_error("single_stage pipeline cannot contain layout or routes");
        Json page = pipeline.at("page");
        const auto name = page.at("model").get<std::string>();
        const auto& model = binding(name);
        apply_binding(page, model);
        page["model"] = model.at("executor");
        page["binding_id"] = name;
        normalized["page_model"] = std::move(page);
    } else if (mode == "two_stage") {
        if (pipeline.contains("page"))
            throw std::runtime_error("two_stage pipeline cannot contain page");
        Json layout = pipeline.at("layout");
        const auto& layout_model = binding(layout.at("model").get<std::string>());
        apply_binding(layout, layout_model);
        layout["model"] = layout_model.at("executor");
        if (!layout.contains("provider")) layout["provider"] = layout.at("adapter");
        normalized["layout"] = std::move(layout);
        normalized["routes"] = pipeline.at("routes");
        for (auto& [type, route] : normalized["routes"].items()) {
            if (!route.is_object()) throw std::runtime_error("v2 route must be an object: " + type);
            if (route.value("action", std::string{}) == "save_crop") route["action"] = "image";
            const bool table = route.value("task", std::string{}) == "table_recognition";
            route.erase("task");
            if (route.contains("model") && route.contains("models"))
                throw std::runtime_error("v2 route cannot set both model and models: " + type);
            auto resolve = [&](Json& candidate, const std::string& name) {
                const auto& model = binding(name);
                apply_binding(candidate, model);
                candidate["model"] = model.at("executor");
                candidate["binding_id"] = name;
            };
            if (route.contains("model")) {
                // Preserve the legacy single-binding table default. A list
                // of candidates uses each binding's own task decoder.
                if (table && !route.contains("adapter")) route["adapter"] = "table";
                resolve(route, route.at("model").get<std::string>());
            }
            if (route.contains("models")) {
                if (!route.at("models").is_array())
                    throw std::runtime_error("v2 route models must be an array: " + type);
                Json candidates = Json::array();
                for (const auto& name : route.at("models")) {
                    Json candidate = Json::object();
                    for (const auto* key : {"adapter", "preprocess", "prompt", "response_path"})
                        if (route.contains(key)) candidate[key] = route.at(key);
                    resolve(candidate, name.get<std::string>());
                    candidates.push_back(std::move(candidate));
                }
                route.erase("models");
                route["candidates"] = std::move(candidates);
            }
        }
    } else throw std::runtime_error("invalid v2 pipeline.mode: " + mode);
    return normalized;
}
} // namespace omniocr
