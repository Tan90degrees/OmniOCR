#pragma once
#include "memory_budget.hpp"

namespace omniocr {
using OwnedPageConsumer = std::function<void(int, Image&&, MemoryLease)>;
struct DocumentReadHooks {
    int start=0;
    std::function<bool(int,bool)> yield;
    // A temporary input lease covers the converter or the document probe.
    std::function<MemoryLease(bool, uint64_t)> input;
    std::function<MemoryLease(int, int, bool, uint64_t)> page;
    std::function<uint64_t(int, int)> decoded_page_bytes, decode_workspace_bytes;
    std::function<void(int)> page_count;
};
void read_document_owned(const fs::path&, const Json&, const OwnedPageConsumer&,
                         const DocumentReadHooks& = {});
Json pdfium_metrics();
std::optional<Image> render_region(const fs::path&,const Json&,int,int,int,std::array<int,4>,int);
void read_pdfium(const fs::path&, const Json&, const OwnedPageConsumer&, const DocumentReadHooks&);
void read_tiff_owned(const fs::path&, const Json&, const OwnedPageConsumer&,
                     const DocumentReadHooks&);
std::array<int, 2> read_image_dimensions(const fs::path&, const ImageLimits&);
uint64_t zip_declared_expanded_bytes(const fs::path&, uint64_t size);
} // namespace omniocr
