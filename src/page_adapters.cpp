#include "omniocr/plugins.hpp"

namespace omniocr {
std::vector<Box> parse_region_geometry(const Json&, const Json&, int, int, bool);

std::vector<Region> decode_page_markdown(const Json& raw, const Json& settings, int w, int h) {
    Region r;
    r.box.type = r.box.raw_type = "text";
    r.box.bbox = {0., 0., double(w), double(h)};
    r.box.reading_order = 0;
    r.box.provenance["adapter"] = settings.at("adapter");
    r.text = raw.is_string() ? raw.get<std::string>() : raw.at("text").get<std::string>();
    return {std::move(r)};
}
std::vector<Region> decode_page_blocks(const Json& raw, const Json& settings, int w, int h) {
    auto boxes = parse_region_geometry(raw, settings, w, h, true);
    const auto& items = (raw.contains("res") ? raw.at("res") : raw).at("blocks");
    std::vector<Region> result;
    result.reserve(boxes.size());
    for (auto& box : boxes) {
        const auto& item = items.at(box.source_index);
        Region r;
        r.box = std::move(box);
        r.text = item.value("text", std::string{});
        r.raw_text = item.value("raw_text", std::string{});
        result.push_back(std::move(r));
    }
    return result;
}
} // namespace omniocr
