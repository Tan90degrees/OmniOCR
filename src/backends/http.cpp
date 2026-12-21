#include "http_client.hpp"
#include <curl/curl.h>
#include <cstdlib>
#include <set>
#include <limits>
#include <stdexcept>

namespace omniocr {
namespace {
void initialize_curl() {
    struct CurlRuntime {
        CurlRuntime() { if (curl_global_init(CURL_GLOBAL_DEFAULT)) throw std::runtime_error("curl init failed"); }
        ~CurlRuntime() { curl_global_cleanup(); }
    };
    static CurlRuntime runtime;
}
} // namespace
struct HttpClient::Impl {
    Json settings;
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl{nullptr, curl_easy_cleanup};
    explicit Impl(Json value) : settings(std::move(value)) {
        initialize_curl();
        curl.reset(curl_easy_init());
        if (!curl) throw std::runtime_error("curl handle allocation failed");
    }
};
HttpClient::HttpClient(Json settings) : impl_(std::make_unique<Impl>(std::move(settings))) {}
HttpClient::~HttpClient() = default;

Json HttpClient::post(const Json& payload) {
    const auto body = payload.dump();
    return request(&body, nullptr, {}, Json{});
}
Json HttpClient::post_multipart(const std::vector<uint8_t>& png, const std::string& image_field, const Json& fields) {
    return request(nullptr, &png, image_field, fields);
}
Json HttpClient::post_envelope(const Json& envelope) {
    if (!envelope.is_object() || envelope.contains("json") == envelope.contains("body"))
        throw std::runtime_error("HTTP plugin must return exactly one of json or body");
    for (const auto& [key, value] : envelope.items())
        if (key != "json" && key != "body" && key != "headers" && key != "content_type" && key != "decode_response")
            throw std::runtime_error("unsupported HTTP plugin envelope field");
    if (envelope.contains("json")) {
        const auto body = envelope.at("json").dump();
        return request(&body, nullptr, {}, Json{}, &envelope);
    }
    const auto& body = envelope.at("body").get_ref<const std::string&>();
    return request(&body, nullptr, {}, Json{}, &envelope);
}
Json HttpClient::request(const std::string* body, const std::vector<uint8_t>* png,
                         const std::string& image_field, const Json& fields, const Json* envelope) {
    throw_if_cancelled();
    const auto& settings = impl_->settings;
    const auto& curl = impl_->curl;
    const auto url = settings.at("endpoint").get<std::string>();
    struct Response { std::string body; size_t limit; bool exceeded = false; } response{{}, settings.value("max_response_bytes", size_t(16777216))};
    auto receive = +[](char* ptr, size_t size, size_t nmemb, void* user) -> size_t {
        auto& r = *static_cast<Response*>(user);
        if (size && nmemb > std::numeric_limits<size_t>::max() / size) return 0;
        const size_t bytes = size * nmemb;
        if (bytes > r.limit - r.body.size()) { r.exceeded = true; return 0; }
        try { r.body.append(ptr, bytes); } catch (...) { return 0; }
        return bytes;
    };
    auto headers = std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>(nullptr, curl_slist_free_all);
    auto add_header = [&](const char* value) {
        auto* next = curl_slist_append(headers.get(), value);
        if (!next) throw std::runtime_error("HTTP header allocation failed");
        headers.release();
        headers.reset(next);
    };
    const auto key_env = settings.value("api_key_env", std::string{});
    if (envelope) {
        auto check_value = [](const std::string& text) {
            if (text.empty() || text.size() > 8192) throw std::runtime_error("invalid HTTP plugin header value");
            for (unsigned char c : text)
                if (c < 32 || c == 127) throw std::runtime_error("invalid HTTP plugin header value");
        };
        auto type = envelope->value("content_type", envelope->contains("json") ? "application/json" : "text/plain");
        check_value(type);
        add_header(("Content-Type: " + type).c_str());
        if (envelope->contains("headers")) {
            const auto& custom = envelope->at("headers");
            if (!custom.is_object() || custom.size() > 64)
                throw std::runtime_error("invalid HTTP plugin headers");
            std::set<std::string> reserved{"host", "content-length", "content-type", "transfer-encoding",
                "connection", "expect", "te", "trailer", "upgrade", "proxy-authorization", "proxy-connection"};
            if (!key_env.empty()) reserved.insert("authorization");
            for (const auto& [name, value] : custom.items()) {
                if (name.empty() || name.size() > 128 ||
                    name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!#$%&'*+-.^_|~") != std::string::npos)
                    throw std::runtime_error("invalid HTTP plugin header name");
                auto lower = name;
                for (auto& c : lower) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
                if (!reserved.insert(lower).second)
                    throw std::runtime_error("reserved or duplicate HTTP plugin header");
                const auto& text = value.get_ref<const std::string&>();
                check_value(text);
                add_header((name + ": " + text).c_str());
            }
        }
    } else if (body) add_header("Content-Type: application/json");
    if (!key_env.empty()) {
        auto* key = std::getenv(key_env.c_str());
        if (!key || !*key) { throw std::runtime_error("missing API key environment variable: " + key_env); }
        std::string header = "Authorization: Bearer " + std::string(key);
        if (header.find_first_of("\r\n") != std::string::npos) { throw std::runtime_error("invalid API key"); }
        add_header(header.c_str());
    }
    std::unique_ptr<curl_mime, decltype(&curl_mime_free)> mime(nullptr, curl_mime_free);
    if (png) {
        mime.reset(curl_mime_init(curl.get()));
        if (!mime) throw std::runtime_error("HTTP multipart allocation failed");
        auto part = curl_mime_addpart(mime.get());
        if (!part || curl_mime_name(part, image_field.c_str()) ||
            curl_mime_filename(part, "image.png") || curl_mime_type(part, "image/png") ||
            curl_mime_data(part, reinterpret_cast<const char*>(png->data()), png->size()))
            throw std::runtime_error("HTTP multipart image allocation failed");
        for (const auto& [key, value] : fields.items()) {
            part = curl_mime_addpart(mime.get());
            const auto text = value.is_string() ? value.get<std::string>() : value.dump();
            if (!part || curl_mime_name(part, key.c_str()) || curl_mime_data(part, text.data(), text.size()))
                throw std::runtime_error("HTTP multipart field allocation failed");
        }
    }
    // Reset request pointers before local bodies/headers disappear, including on
    // exceptions. easy_reset retains the live connection, DNS and TLS caches.
    struct ResetOptions {
        CURL* handle;
        ~ResetOptions() { curl_easy_reset(handle); }
    } reset{curl.get()};
    curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get());
    if (body) {
        curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, body->data());
        curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE_LARGE, curl_off_t(body->size()));
    } else if (curl_easy_setopt(curl.get(), CURLOPT_MIMEPOST, mime.get()))
        throw std::runtime_error("cannot set HTTP multipart body");
    curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, receive);
    curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_MAXCONNECTS, 1L);
    curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT, long(settings.value("connect_timeout_seconds", 10)));
    curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT, long(settings.value("timeout_seconds", 120)));
    curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION,
        +[](void*, curl_off_t, curl_off_t, curl_off_t, curl_off_t) -> int {
            return cancellation_requested() ? 1 : 0;
        });
    const auto rc = curl_easy_perform(curl.get());
    if (rc == CURLE_ABORTED_BY_CALLBACK && cancellation_requested()) throw Cancelled();
    if (rc != CURLE_OK) {
        const auto kind = response.exceeded ? HttpTransportError::ResponseLimit :
            rc == CURLE_OPERATION_TIMEDOUT ? HttpTransportError::Timeout :
            (rc == CURLE_COULDNT_CONNECT || rc == CURLE_COULDNT_RESOLVE_HOST ||
             rc == CURLE_SEND_ERROR || rc == CURLE_RECV_ERROR || rc == CURLE_GOT_NOTHING) ?
                HttpTransportError::Connection : HttpTransportError::Other;
        throw HttpTransportError(kind, std::string("HTTP transport failed: ") + curl_easy_strerror(rc));
    }
    long status = 0; curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
    if (status < 200 || status >= 300) throw HttpStatusError(status);
    response_bytes_=response.body.size();
    if (settings.value("response_format", std::string("json")) == "text") return std::move(response.body);
    return Json::parse(response.body);
}
// Preserve the public one-shot helper for existing custom models.
Json post_json(const Json& settings, const Json& payload) {
    return HttpClient(settings).post(payload);
}
} // namespace omniocr
