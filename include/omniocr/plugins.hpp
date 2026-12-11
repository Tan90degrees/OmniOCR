#pragma once
#include "omniocr/core.hpp"
#include <functional>
#include <string>
#include <vector>

namespace omniocr {
// Request-local mapping from model coordinates to original rendered-page pixels.
// Only planar transforms are represented here; curved-page unwarping needs a
// separate mesh-based geometry plugin.
struct TransformContext {
    int page_width = 0, page_height = 0;
    std::array<double,9> model_to_page{1,0,0, 0,1,0, 0,0,1};
    std::array<double,2> to_page(double x, double y) const;
};
TransformContext make_transform_context(const Json& layout, int page_width, int page_height);

// Built-in adapters are registered once per process. Startup registration is
// permitted; all registration must finish before Pipeline workers start.
using LayoutAdapter = std::function<std::vector<Box>(const Json&, const Json&, int, int)>;
// In-place, geometry-preserving preprocessing after binding resize. The
// adapter must keep dimensions and RGB length unchanged and be thread safe.
using ImagePreprocessor = std::function<void(Image&, const Json&)>;
void register_image_preprocessor(std::string id, ImagePreprocessor adapter);
bool has_image_preprocessor(const std::string& id);
void preprocess_image(const std::string& id, Image&, const Json& options);
using PageAdapter = std::function<std::vector<Region>(const Json&, const Json&, int, int)>;
using CropAdapter = std::function<Image(const Image&, const Box&, const Json&)>;
struct RecognitionResult { std::string text, raw_text; };
using RecognitionAdapter = std::function<RecognitionResult(const Json&, const Json&)>;
using BackendFactory = std::function<std::unique_ptr<Model>(const Json&, size_t)>;

void load_plugins(const Json& config); // load only trusted deployment configuration at startup
void register_layout_adapter(std::string id, LayoutAdapter adapter);
void register_page_adapter(std::string id, PageAdapter adapter);
void register_crop_adapter(std::string id, CropAdapter adapter);
void register_recognition_adapter(std::string id, RecognitionAdapter adapter);
void register_backend(std::string id, BackendFactory factory);
bool has_layout_adapter(const std::string& id);
bool has_page_adapter(const std::string& id);
bool has_crop_adapter(const std::string& id);
bool has_recognition_adapter(const std::string& id);
bool has_backend(const std::string& id);
std::vector<Box> parse_layout(const Json&, const Json&, int width, int height);
std::vector<Region> decode_page(const Json&, const Json&, int width, int height);
Image crop_region(const Image&, const Box&, const Json& route);
RecognitionResult decode_recognition(const Json&, const Json& route, const std::string& box_type);
// Built-in model executors are registered here; individual model adapters do
// not own or recreate model weights. ModelRegistry controls leasing.
std::unique_ptr<Model> create_backend_model(const Json&, size_t index);
} // namespace omniocr
