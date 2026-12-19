#include "pdfium_protocol.hpp"
#include <fpdfview.h>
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
    std::vector<Size> sizes(count);
    for (int i = 0; i < count; ++i) {
        FS_SIZEF size{};
        if (!FPDF_GetPageSizeByIndexF(doc.get(), i, &size)) return reply(invalid);
        sizes[i] = {size.width, size.height};
    }
    reply(count);
    transfer(sizes.data(), sizes.size()*sizeof(Size), true);
    for (;;) {
        Render request{};
        transfer(&request, sizeof(request), false);
        if (!request.page) {
            doc.reset();
            return reply(ok);
        }
        auto w = request.width, h = request.height;
        if (request.page > uint32_t(count) || !w || !h || w > max_edge || h > max_edge) std::_Exit(1);
        std::unique_ptr<std::remove_pointer_t<FPDF_PAGE>, decltype(&FPDF_ClosePage)> page(
            FPDF_LoadPage(doc.get(), int(request.page)-1), FPDF_ClosePage);
        if (!page) return reply(render_failed);
        std::vector<uint8_t> pixels(size_t(w)*h*3, 255);
        std::unique_ptr<std::remove_pointer_t<FPDF_BITMAP>, decltype(&FPDFBitmap_Destroy)> bitmap(
            FPDFBitmap_CreateEx(w, h, FPDFBitmap_BGR, pixels.data(), w*3), FPDFBitmap_Destroy);
        if (!bitmap) return reply(render_failed);
        FPDF_RenderPageBitmap(bitmap.get(), page.get(), 0, 0, w, h, 0,
                              FPDF_ANNOT | FPDF_REVERSE_BYTE_ORDER | FPDF_RENDER_LIMITEDIMAGECACHE);
        bitmap.reset();
        page.reset();
        reply(ok);
        transfer(pixels.data(), pixels.size(), true);
    }
}
} // namespace

int main() {
    // stdin is a private, full-duplex Unix socket. No listener or shared path.
    // The socket closes when the parent exits. Avoid PR_SET_PDEATHSIG:
    // on Linux it tracks the spawning reader thread, which may be short-lived.
    // Do not keep unrelated server sockets or upload files alive.
#ifdef SYS_close_range
    if (syscall(SYS_close_range, 3u, UINT_MAX, 0) != 0)
#endif
    {
        const long limit = sysconf(_SC_OPEN_MAX);
        for (long fd = 3; fd < limit; ++fd) close(int(fd));
    }
    FPDF_InitLibrary();
    for (;;) serve();
}
