#include "document_reader.hpp"
#include <tiffio.h>
#include <algorithm>
#include <stdexcept>

namespace omniocr {
void read_tiff_owned(const fs::path& input, const Json& settings,
                     const OwnedPageConsumer& consume, const DocumentReadHooks& hooks) {
    auto probe = hooks.input ? hooks.input(false, fs::file_size(input)) : MemoryLease{};
    std::unique_ptr<TIFF, decltype(&TIFFClose)> file(TIFFOpen(input.c_str(), "r"), TIFFClose);
    if (!file) throw std::runtime_error("cannot open TIFF");
    const auto limits = image_file_limits(settings);
    const int max_pages = settings.value("max_pages", 1000);
    int pages = 0;
    // Validate all primary image directories before emitting pages; never truncate.
    while (true) {
        throw_if_cancelled();
        if (++pages > max_pages) throw std::runtime_error("TIFF page count exceeds limit");
        uint32_t w = 0, h = 0;
        if (!TIFFGetField(file.get(), TIFFTAG_IMAGEWIDTH, &w) ||
            !TIFFGetField(file.get(), TIFFTAG_IMAGELENGTH, &h) || !w || !h ||
            w > INT32_MAX || h > INT32_MAX)
            throw std::runtime_error("invalid TIFF dimensions");
        if (uint64_t(w) * h > limits.max_pixels) throw std::runtime_error("TIFF image exceeds max_pixels");
        if (w > uint32_t(limits.max_width)) throw std::runtime_error("TIFF image exceeds max_width");
        if (h > uint32_t(limits.max_height)) throw std::runtime_error("TIFF image exceeds max_height");
        if (TIFFLastDirectory(file.get())) break;
        if (!TIFFReadDirectory(file.get())) throw std::runtime_error("invalid TIFF page directory");
    }
    if (!TIFFSetDirectory(file.get(), 0)) throw std::runtime_error("cannot rewind TIFF");
    if (hooks.page_count) hooks.page_count(pages);
    probe = {};
    for (int page = 1; page <= pages; ++page) {
        uint32_t w = 0, h = 0;
        TIFFGetField(file.get(), TIFFTAG_IMAGEWIDTH, &w);
        TIFFGetField(file.get(), TIFFTAG_IMAGELENGTH, &h);
        auto lease = hooks.page ? hooks.page(int(w), int(h), false, 0) : MemoryLease{};
        Image image;
        {
            std::vector<uint32_t> rgba(size_t(w) * h);
            if (!TIFFReadRGBAImageOriented(file.get(), w, h, rgba.data(), ORIENTATION_TOPLEFT, 1))
                throw std::runtime_error("TIFF page decoding failed");
            image = {int(w), int(h), std::vector<uint8_t>(size_t(w) * h * 3)};
            for (size_t i = 0; i < rgba.size(); ++i) {
                // libtiff premultiplies alpha. Composite on white.
                unsigned a = TIFFGetA(rgba[i]);
                image.rgb[i * 3] = uint8_t(std::min(255u, unsigned(TIFFGetR(rgba[i])) + 255 - a));
                image.rgb[i * 3 + 1] = uint8_t(std::min(255u, unsigned(TIFFGetG(rgba[i])) + 255 - a));
                image.rgb[i * 3 + 2] = uint8_t(std::min(255u, unsigned(TIFFGetB(rgba[i])) + 255 - a));
            }
        }
        consume(page, std::move(image), std::move(lease));
        if (page < pages && !TIFFReadDirectory(file.get())) throw std::runtime_error("missing TIFF page");
    }
}
void read_tiff(const fs::path& input, const Json& settings,
               const std::function<void(int, const Image&)>& consume) {
    read_tiff_owned(input, settings, [&](int page, Image&& image, MemoryLease) { consume(page, image); }, {});
}
} // namespace omniocr
