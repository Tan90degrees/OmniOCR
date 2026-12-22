#include <chrono>
#include "allocator.hpp"
#include "pdfium_protocol.hpp"
#include <fpdfview.h>
#include <fpdf_edit.h>
#include <sys/mman.h>
#include <algorithm>
#include <cmath>
#include <cerrno>
#include <cstdlib>
#include <memory>
#include <type_traits>
#include <string>
#include <vector>
#include <sys/socket.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <climits>

namespace {
using namespace pdfipc;
void transfer(void* data, size_t bytes, bool writing) {
    auto* p = static_cast<char*>(data);
    while (bytes) {
        ssize_t n = writing ? send(0, p, bytes, MSG_NOSIGNAL) : recv(0, p, bytes, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) std::_Exit(0);
        p += n;
        bytes -= n;
    }
}
void reply(int32_t status) { transfer(&status, sizeof(status), true); }

Content inspect(FPDF_PAGE page) {
    Content info;
    const auto w=FPDF_GetPageWidthF(page), h=FPDF_GetPageHeightF(page);
    const int objects=FPDFPage_CountObjects(page);
    if (objects>256 || objects<0 || w<=0 || h<=0) return {};
    for (int i=0;i<objects;++i) {
        auto obj=FPDFPage_GetObject(page,i);
        switch (FPDFPageObj_GetType(obj)) {
        case FPDF_PAGEOBJ_TEXT: {
            const auto mode=FPDFTextObj_GetTextRenderMode(obj);
            if (mode==FPDF_TEXTRENDERMODE_INVISIBLE || mode==FPDF_TEXTRENDERMODE_CLIP) break;
            float size=0;
            if (FPDFTextObj_GetFontSize(obj,&size) && size>0)
                info.min_font=info.min_font?std::min(info.min_font,size):size;
            info.vector=1;
            break;
        }
        case FPDF_PAGEOBJ_PATH: info.vector=1; break;
        case FPDF_PAGEOBJ_IMAGE: {
            float l,b,r,t;
            unsigned x,y;
            if (!FPDFPageObj_GetBounds(obj,&l,&b,&r,&t) ||
                !FPDFImageObj_GetImagePixelSize(obj,&x,&y) ||
                r-l<w*.95 || t-b<h*.95 || info.scan_dpi) return {};
            info.scan_dpi=72.f*std::min(x/(r-l),y/(t-b));
            break;
        }
        default: return {};
        }
    }
    return info;
}

void serve() {
    Open open{};
    transfer(&open, sizeof(open), false);
    if (!open.length || open.length > 4096 || !open.limit || open.limit > 100000) std::_Exit(1);
    std::string path(open.length, 0);
    transfer(path.data(), path.size(), false);
    std::unique_ptr<std::remove_pointer_t<FPDF_DOCUMENT>, decltype(&FPDF_CloseDocument)> doc(
        FPDF_LoadDocument(path.c_str(), nullptr), FPDF_CloseDocument);
    if (!doc) return reply(FPDF_GetLastError() == FPDF_ERR_PASSWORD ? password : invalid);
    const int count = FPDF_GetPageCount(doc.get());
    if (count <= 0) return reply(invalid);
    if (uint32_t(count) > open.limit) return reply(over_limit);
    if (open.start>=uint32_t(count)) return reply(invalid);
    const unsigned span=std::min(open.span,uint32_t(count)-open.start);
    std::vector<Size> sizes(span);
    for (unsigned i = 0; i < span; ++i) {
        FS_SIZEF size{};
        if (!FPDF_GetPageSizeByIndexF(doc.get(), open.start+i, &size)) return reply(invalid);
        sizes[i] = {size.width, size.height};
    }
    reply(count);
    transfer(sizes.data(), sizes.size()*sizeof(Size), true);
    for (;;) {
        Render request{};
        transfer(&request, sizeof(request), false);
        static auto last_purge=std::chrono::steady_clock::time_point{};
        if (request.pressure && std::chrono::steady_clock::now()-last_purge>=std::chrono::seconds(5)) {
            omniocr::heap::purge();
            last_purge=std::chrono::steady_clock::now();
        }
        if (!request.page) {
            doc.reset();
            auto stats=omniocr::heap::snapshot();
            reply(ok);
            transfer(&stats,sizeof(stats),true);
            return;
        }
        auto w = request.width, h = request.height;
        if (request.page > uint32_t(count) || !w || !h || w > max_edge || h > max_edge) std::_Exit(1);
        std::unique_ptr<std::remove_pointer_t<FPDF_PAGE>, decltype(&FPDF_ClosePage)> page(
            FPDF_LoadPage(doc.get(), int(request.page)-1), FPDF_ClosePage);
        if (!page) return reply(render_failed);
        if (request.inspect) {
            auto content=inspect(page.get());
            reply(ok);
            transfer(&content,sizeof(content),true);
            continue;
        }
        const auto bytes=size_t(w)*h*3;
        std::vector<uint8_t> pixels;
        void* data=nullptr;
        if (request.shared) {
            data=mmap(nullptr,bytes,PROT_READ|PROT_WRITE,MAP_SHARED,3,0);
            if (data==MAP_FAILED) return reply(render_failed);
            std::fill_n(static_cast<uint8_t*>(data),bytes,255);
        } else {
            pixels.assign(bytes,255);
            data=pixels.data();
        }
        std::unique_ptr<std::remove_pointer_t<FPDF_BITMAP>, decltype(&FPDFBitmap_Destroy)> bitmap(
            FPDFBitmap_CreateEx(w, h, FPDFBitmap_BGR, data, w*3), FPDFBitmap_Destroy);
        if (!bitmap) {
            if (request.shared) munmap(data,bytes);
            return reply(render_failed);
        }
        FPDF_RenderPageBitmap(bitmap.get(), page.get(), -int(request.x), -int(request.y),
                              request.full_w?request.full_w:w, request.full_h?request.full_h:h, 0,
                              FPDF_ANNOT | FPDF_REVERSE_BYTE_ORDER | FPDF_RENDER_LIMITEDIMAGECACHE);
        bitmap.reset();
        page.reset();
        reply(ok);
        if (request.shared) munmap(data,bytes);
        else transfer(pixels.data(), pixels.size(), true);
    }
}
} // namespace

int main(int argc, char**) {
    const unsigned first=argc>1?4:3;
    // stdin is a private, full-duplex Unix socket. No listener or shared path.
    // The socket closes when the parent exits. Avoid PR_SET_PDEATHSIG:
    // on Linux it tracks the spawning reader thread, which may be short-lived.
    // Do not keep unrelated server sockets or upload files alive.
#ifdef SYS_close_range
    if (syscall(SYS_close_range, first, UINT_MAX, 0) != 0)
#endif
    {
        const long limit = sysconf(_SC_OPEN_MAX);
        for (long fd = first; fd < limit; ++fd) close(int(fd));
    }

    omniocr::heap::initialize();
    FPDF_InitLibrary();
    for (;;) serve();
}
