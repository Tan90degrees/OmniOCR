#pragma once
#include <cstdint>

namespace pdfipc {
// Local socketpair between binaries from the same build. A document starts
// with Open + path bytes; the response is a count and a Size per page.
// Render uses one-based pages. Page zero closes the document.
struct Open { uint32_t length, limit, start, span; };
struct Size { float width, height; };
struct Render { uint32_t page, width, height;
    uint32_t full_w=0, full_h=0, x=0, y=0;
    uint32_t inspect=0, shared=0, pressure=0; };
struct Content { float scan_dpi=0, min_font=0; uint32_t vector=0; };
enum Status : int32_t { ok = 0, invalid = -1, over_limit = -2, password = -3, render_failed = -4 };
constexpr uint32_t max_edge = 14142; // floor(sqrt(200000000))
}
