#pragma once
#include "omniocr/core.hpp"
#include <stdexcept>

namespace omniocr {
class HttpStatusError : public std::runtime_error {
public:
    explicit HttpStatusError(long status)
        : std::runtime_error("HTTP status " + std::to_string(status)), status(status) {}
    long status;
};
class HttpTransportError : public std::runtime_error {
public:
    enum Kind { Timeout, Connection, ResponseLimit, Other };
    HttpTransportError(Kind kind, const std::string& message)
        : std::runtime_error(message), kind(kind) {}
    Kind kind;
};
// One client per exclusively leased model instance. May move between worker
// threads, but must never execute concurrent requests on the same client.
class HttpClient {
public:
    explicit HttpClient(Json settings);
    ~HttpClient();
    size_t response_bytes() const { return response_bytes_; }
    HttpClient(const HttpClient&) = delete;
    HttpClient& operator=(const HttpClient&) = delete;
    Json post(const Json& payload);
    Json post_envelope(const Json& envelope);
    Json post_multipart(const std::vector<uint8_t>& png, const std::string& image_field, const Json& fields);
private:
    Json request(const std::string* body, const std::vector<uint8_t>* png,
                 const std::string& image_field, const Json& fields,
                 const Json* envelope = nullptr);
    size_t response_bytes_=0;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace omniocr
