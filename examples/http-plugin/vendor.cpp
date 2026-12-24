// Build as a shared library, independently of the OmniOCR executable.
#include "omniocr/plugin_abi.h"
#include <nlohmann/json.hpp>
#include <cstring>
#include <string>

namespace {
using Json = nlohmann::json;

struct Options { std::string tenant; Json parameters; };
void* create(const char* config, size_t len, size_t) {
    try {
        auto settings = Json::parse(config, config + len);
        return new Options{settings.at("plugin_options").at("tenant").get<std::string>(), settings.value("parameters",Json::object())};
    } catch (...) { return nullptr; }
}

Json transform(const Options& options, const Json& input, bool batch) {
    if (input.at("phase") == "request") {
        Json items = Json::array();
        auto add = [&](const Json& item) {
            const auto& data = item.at("image").get_ref<const std::string&>();
            items.push_back({{"png", data.substr(data.find(',') + 1)}, {"instruction", item.at("prompt")},
                             {"size", {item.at("width"), item.at("height")}}});
            if (item.contains("score")) items.back()["detector_score"] = item.at("score");
        };
        if (batch) for (const auto& item : input.at("requests")) add(item);
        else add(input);
        Json payload={{"instances",std::move(items)}};
        const auto& parameters=input.contains("parameters") ? input.at("parameters") : options.parameters;
        if (!parameters.empty()) payload["parameters"]=parameters;
        return {{"headers", {{"X-Tenant", options.tenant}}}, {"json", std::move(payload)},
                {"decode_response", true}};
    }
    const auto& predictions = input.at("response").at("predictions");
    if (!predictions.is_array() || (!batch && predictions.size() != 1))
        throw std::runtime_error("unexpected prediction count");
    Json results = Json::array();
    for (const auto& prediction : predictions) {
        Json item=Json::object();
        if (prediction.contains("markdown") && prediction.at("markdown").is_string())
            item["text"]=prediction.at("markdown");
        else if (batch) item["error"]="missing markdown";
        else throw std::runtime_error("missing markdown");
        for (auto key:{"finish_reason","usage","index","error"})
            if (prediction.contains(key)) item[key]=prediction.at(key);
        results.push_back(std::move(item));
    }
    Json out;
    if (batch) out["results"] = std::move(results);
    else out = std::move(results.at(0));
    for (auto key : {"usage", "finish_reason"})
        if (input.at("response").contains(key)) out[key] = input.at("response").at(key);
    return out;
}

template<bool Batch>
int execute(void* ctx, const char* data, size_t size, char** out, size_t* length, char**, size_t*) {
    try {
        auto text = transform(*static_cast<Options*>(ctx), Json::parse(data, data + size), Batch).dump();
        *out = new char[text.size()];
        std::memcpy(*out, text.data(), text.size());
        *length = text.size();
        return 0;
    } catch (...) { return -1; }
}
void release(void*, char* buffer) { delete[] buffer; }
void destroy(void* ctx) { delete static_cast<Options*>(ctx); }
} // namespace

extern "C" const omniocr_plugin_api_v2* omniocr_plugin_entry_v2() {
    static const omniocr_plugin_api_v2 api = {
        {OMNIOCR_PLUGIN_ABI_V2, sizeof(omniocr_plugin_api_v2), "vendor.ocr", "http_request",
         create, execute<false>, release, destroy}, execute<true>};
    return &api;
}
