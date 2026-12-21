#pragma once
#include "omniocr/plugins.hpp"
#include "memory_budget.hpp"

namespace omniocr {
// Bindings hold task options; the registry still owns one pool per executor.
inline void validate_model_stage(const Json& stage) {
    if (stage.contains("prompt") && !stage.at("prompt").is_string())
        throw std::runtime_error("model stage prompt must be a string");
    if (stage.contains("response_path"))
        (void)Json::json_pointer(stage.at("response_path").get<std::string>());
    if (!stage.contains("preprocess")) return;
    const auto& p = stage.at("preprocess");
    if (!p.is_object()) throw std::runtime_error("model stage preprocess must be an object");
    for (const auto& [key, value] : p.items())
        if (key != "resize" && key != "color" && key != "adapter" && key != "options" && key != "workspace_bytes")
            throw std::runtime_error("unknown model stage preprocess option: " + key);
    if (p.contains("resize")) {
        if (!p.at("resize").is_array() || p.at("resize").size() != 2)
            throw std::runtime_error("model stage resize requires [width,height]");
        for (const auto& n : p.at("resize")) {
            if (!n.is_number_integer() || n <= 0 || n > 8192)
                throw std::runtime_error("model stage resize dimensions must be integers in 1..8192");
        }
        if (stage.contains("image_size") || stage.contains("transform"))
            throw std::runtime_error("model stage resize cannot be combined with image_size or explicit transform");
    }
    if (p.contains("color") && p.at("color") != "rgb" && p.at("color") != "grayscale")
        throw std::runtime_error("model stage preprocess color must be rgb or grayscale");
    if (p.contains("adapter") && (p.contains("color") || !has_image_preprocessor(p.at("adapter").get<std::string>())))
        throw std::runtime_error("invalid image preprocessor adapter or conflicting color");
    if (p.contains("options") && !p.at("options").is_object())
        throw std::runtime_error("image preprocessor options must be an object");
    if (p.contains("workspace_bytes")) {
        const auto& bytes = p.at("workspace_bytes");
        if (!bytes.is_number_integer() || bytes < 0 || bytes > (1ULL << 40))
            throw std::runtime_error("invalid image preprocessor workspace_bytes");
    }
}

struct StageShape {
    int width, height;
    std::string adapter;
    bool allocates(const Image& src) const { return !adapter.empty() || width != src.width || height != src.height; }
};
inline StageShape stage_shape(const Json& stage, const Image& image) {
    StageShape shape{image.width, image.height, {}};
    const Json* size = stage.contains("image_size") ? &stage.at("image_size") : nullptr;
    if (stage.contains("preprocess")) {
        const auto& p = stage.at("preprocess");
        shape.adapter = p.value("adapter", p.value("color", "rgb") == "grayscale" ? "grayscale" : "");
        if (p.contains("resize")) size = &p.at("resize");
    }
    if (size) {
        shape.width = size->at(0).get<int>();
        shape.height = size->at(1).get<int>();
    }
    return shape;
}
inline uint64_t stage_workspace(ModelRegistry& registry, const Json& stage, const Image& image,
                                const std::string& prompt) {
    const auto shape = stage_shape(stage, image);
    const auto scratch = shape.allocates(image) ? uint64_t(shape.width) * shape.height * 3 : 0;
    const auto executor = registry.estimated_workspace_bytes(
        stage.at("model"), Image{shape.width, shape.height, {}}, prompt.size());
    const auto custom = stage.contains("preprocess") ? stage.at("preprocess").value("workspace_bytes", uint64_t(0)) : 0;
    return memory::add(scratch, std::max(custom, executor));
}
inline const Json& select_model_response(const Json& raw, const Json& stage) {
    if (!stage.contains("response_path")) return raw;
    return raw.at(Json::json_pointer(stage.at("response_path").get<std::string>()));
}
inline Json call_model_stage(ModelRegistry& registry, const Json& stage, const Image& image,
                             const std::string& prompt, std::array<int, 2>* actual_size = nullptr, std::optional<double> score = std::nullopt) {
    const auto shape = stage_shape(stage, image);
    Image prepared;
    const Image* input = &image;
    if (shape.allocates(image)) {
        prepared = (shape.width == image.width && shape.height == image.height) ?
            image : image.resize(shape.width, shape.height);
        if (!shape.adapter.empty()) {
            static const Json empty = Json::object();
            const auto& p = stage.at("preprocess");
            preprocess_image(shape.adapter, prepared, p.contains("options") ? p.at("options") : empty);
        }
        input = &prepared;
    }
    return registry.infer(stage.at("model"), *input, prompt, actual_size, score);
}

inline void map_box_pixels(Box& box, double sx, double sy) {
    auto scale = [=](std::array<double, 4>& b) {
        b[0] *= sx; b[1] *= sy; b[2] *= sx; b[3] *= sy;
    };
    scale(box.bbox);
    if (box.crop_bbox) scale(*box.crop_bbox);
    for (auto& p : box.polygon) { p[0] *= sx; p[1] *= sy; }
}
} // namespace omniocr
