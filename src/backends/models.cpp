#include "omniocr/tensor.hpp"
#include "http_client.hpp"
#include "../http_plugin.hpp"
#include <stdexcept>

namespace omniocr {
namespace {
class HttpModel final : public Model {
    Json config_;
    HttpClient client_;
    std::unique_ptr<HttpClient> batch_client_;
    HttpPlugin plugin_;

    Json post(HttpClient& client, Json payload, bool batch = false) {
        if (!plugin_) return client.post(payload);
        throw_if_cancelled();
        payload["phase"] = "request";
        auto envelope = plugin_(payload, batch);
        payload = nullptr;
        const bool decode = envelope.value("decode_response", false);
        auto response = client.post_envelope(envelope);
        if (!decode) return response;
        throw_if_cancelled();
        envelope = nullptr;
        Json input = {{"phase", "response"}};
        input["response"] = std::move(response);
        return plugin_(input, batch);
    }

    size_t last_tokens_ = 0;
    size_t last_completion_tokens_ = 0;
public:
    HttpModel(Json config, size_t index) : config_(std::move(config)), client_(config_) {
        if (config_.contains("request_plugin")) plugin_ = make_http_plugin(config_, index);
        if (config_.contains("batch_endpoint")) {
            auto settings = config_;
            settings["endpoint"] = config_.at("batch_endpoint");
            batch_client_ = std::make_unique<HttpClient>(std::move(settings));
        }
    }
    bool supports_batch() const override { return config_.at("backend") == "http_json" && !!batch_client_; }
    size_t last_usage_tokens() const override { return last_tokens_; }
    size_t last_completion_tokens() const override { return last_completion_tokens_; }
    std::vector<Json> infer_batch(const std::vector<BatchInput>& inputs) override {
        if (!supports_batch() || inputs.empty())
            throw std::runtime_error("HTTP backend has no native batch endpoint");
        Json requests = Json::array();
        for (const auto& input : inputs) {
            if (!input.image) throw std::runtime_error("null batch image");
            requests.push_back({{"image", "data:image/png;base64," + base64(input.image->png())},
                {"width", input.image->width}, {"height", input.image->height}, {"prompt", input.prompt}});
        }
        auto response = post(*batch_client_, {{"requests", std::move(requests)}}, true);
        const auto& results = response.at("results");
        if (!results.is_array() || results.size() != inputs.size())
            throw std::runtime_error("HTTP batch response count mismatch");
        return results.get<std::vector<Json>>();
    }
    Json infer(const Image& image, const std::string& prompt) override {
        last_tokens_ = 0;
        last_completion_tokens_ = 0;
        if (config_.at("backend") == "http_multipart") {
            auto fields = config_.value("form_fields", Json::object());
            if (config_.contains("prompt_field")) fields[config_.at("prompt_field").get<std::string>()] = prompt;
            return client_.post_multipart(image.png(), config_.value("image_field", "file"), fields);
        }
        const auto data = "data:image/png;base64," + base64(image.png());
        if (config_.at("backend") == "http_json")
            return post(client_, {{"image", data}, {"prompt", prompt}, {"width", image.width}, {"height", image.height}});
        Json messages = Json::array();
        if (config_.contains("system_prompt")) messages.push_back({{"role", "system"}, {"content", config_.at("system_prompt")}});
        messages.push_back({{"role", "user"}, {"content", Json::array({
            {{"type", "image_url"}, {"image_url", {{"url", data}}}},
            {{"type", "text"}, {"text", prompt}}
        })}});
        Json payload = config_.value("parameters", Json::object());
        payload["model"] = config_.at("model"); payload["messages"] = messages; payload["stream"] = false;
        if (!payload.contains("temperature")) payload["temperature"] = 0;
        if (!payload.contains("max_tokens")) payload["max_tokens"] = 4096;
        auto response = client_.post(payload);
        if (response.contains("usage") && response.at("usage").is_object()) {
            const auto& usage = response.at("usage");
            if (usage.contains("total_tokens") && usage.at("total_tokens").is_number_unsigned())
                last_tokens_ = usage.at("total_tokens").get<size_t>();
            else if (usage.contains("total_tokens") && usage.at("total_tokens").is_number_integer() &&
                     usage.at("total_tokens").get<int64_t>() > 0)
                last_tokens_ = size_t(usage.at("total_tokens").get<int64_t>());
            if (usage.contains("completion_tokens") && usage.at("completion_tokens").is_number_unsigned())
                last_completion_tokens_ = usage.at("completion_tokens").get<size_t>();
            else if (usage.contains("completion_tokens") && usage.at("completion_tokens").is_number_integer() &&
                     usage.at("completion_tokens").get<int64_t>() > 0)
                last_completion_tokens_ = size_t(usage.at("completion_tokens").get<int64_t>());
        }
        const auto& choice = response.at("choices").at(0);
        if (choice.value("finish_reason", std::string{}) == "length") throw std::runtime_error("vLLM output truncated; raise max_tokens");
        return {{"text", choice.at("message").at("content").get<std::string>()}};
    }
};
class MockModel final : public Model {
    Json config_;
public:
    explicit MockModel(Json c) : config_(std::move(c)) {}
    Json infer(const Image&, const std::string&) override { return config_.at("response"); }
    bool supports_batch() const override { return true; }
    std::vector<Json> infer_batch(const std::vector<BatchInput>& inputs) override {
        return std::vector<Json>(inputs.size(), config_.at("response"));
    }
};
}
std::unique_ptr<Model> make_legacy_model(const Json& config, size_t instance) {
    const auto backend = config.at("backend").get<std::string>();
    if (backend == "vllm" || backend == "http_json" || backend == "http_multipart") return std::make_unique<HttpModel>(config, instance);
    if (backend == "mock") return std::make_unique<MockModel>(config);
    if (backend == "onnx") return make_local_model(config, make_onnx_engine(config));
    if (backend == "acl") return make_local_model(config, make_acl_engine(config, instance));
    throw std::runtime_error("unknown backend: " + backend);
}
} // namespace omniocr
