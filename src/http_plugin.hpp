#pragma once
#include "omniocr/core.hpp"

namespace omniocr {
// Each leased HTTP handle has a separate plugin instance. Never serialize
// independent HTTP calls through a process-wide callback lock.
using HttpPlugin = std::function<Json(const Json&, bool batch)>;
bool has_http_plugin(const std::string& id, bool batch);
HttpPlugin make_http_plugin(const Json& config, size_t instance);
} // namespace omniocr
