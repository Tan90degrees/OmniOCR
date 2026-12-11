#include "document_reader.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <poll.h>
#include <regex>
#include <set>
#include <signal.h>
#include <spawn.h>
#include <stdexcept>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
namespace omniocr {
TempDir::TempDir() {
    std::string pattern = (fs::temp_directory_path() / "omniocr-XXXXXX").string();
    if (!mkdtemp(pattern.data())) throw std::runtime_error("cannot create temporary directory");
    path = pattern;
}
TempDir::~TempDir() { std::error_code ec; fs::remove_all(path, ec); }

std::string run_process(const std::vector<std::string>& args, int timeout_seconds) {
    throw_if_cancelled();
    if (args.empty() || timeout_seconds <= 0) throw std::runtime_error("invalid process arguments");
    std::vector<char*> argv;
    for (const auto& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);
    int fds[2];
    if (pipe2(fds, O_CLOEXEC)) throw std::runtime_error("pipe failed");
    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    posix_spawn_file_actions_init(&actions);
    posix_spawnattr_init(&attributes);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
    posix_spawn_file_actions_adddup2(&actions, fds[1], STDERR_FILENO);
    posix_spawn_file_actions_addclose(&actions, fds[0]);
    posix_spawn_file_actions_addclose(&actions, fds[1]);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
    posix_spawnattr_setpgroup(&attributes, 0);
    pid_t pid = -1;
    int rc = posix_spawnp(&pid, argv[0], &actions, &attributes, argv.data(), environ);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attributes);
    close(fds[1]);
    if (rc) { close(fds[0]); throw std::runtime_error("cannot start " + args[0] + ": " + std::strerror(rc)); }
    fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
    struct Cleanup {
        pid_t pid; int fd; bool reaped = false;
        ~Cleanup() {
            kill(-pid, SIGKILL);
            if (!reaped) { int status; while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {} }
            close(fd);
        }
    } cleanup{pid, fds[0]};
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds);
    std::string output;
    auto drain = [&] {
        char buf[4096]; ssize_t n;
        // Limit work per drain, even if the child writes continuously.
        for (int i = 0; i < 256 && (n = read(fds[0], buf, sizeof(buf))) > 0; ++i)
            if (output.size() < 1048576) output.append(buf, std::min(size_t(n), size_t(1048576) - output.size()));
    };
    int status = 0;
    while (true) {
        throw_if_cancelled();
        drain();
        auto done = waitpid(pid, &status, WNOHANG);
        if (done == pid) { cleanup.reaped = true; drain(); break; }
        if (done < 0 && errno != EINTR) throw std::runtime_error("waitpid failed");
        if (std::chrono::steady_clock::now() >= deadline) throw std::runtime_error(args[0] + " timed out");
        pollfd fd{fds[0], POLLIN, 0}; poll(&fd, 1, 20);
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0)
        throw std::runtime_error(args[0] + " failed: " + output.substr(0, 4096));
    return output;
}

const std::vector<std::string>& supported_input_extensions() {
    static const std::vector<std::string> extensions = {
        ".png", ".jpg", ".jpeg", ".bmp", ".ppm", ".pgm", ".tga", ".tif", ".tiff",
        ".pdf", ".doc", ".docx", ".ppt", ".pptx", ".xls", ".xlsx", ".rtf",
        ".odt", ".ods", ".odp", ".epub", ".ofd", ".html", ".htm", ".csv"
    };
    return extensions;
}
bool supports_input_extension(std::string ext) {
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    const auto& extensions = supported_input_extensions();
    return std::find(extensions.begin(), extensions.end(), ext) != extensions.end();
}

// ZIP central-directory metadata only: never inflate archive members here.
// ZIP64/unreadable archives fall back to the configured conversion estimate.
uint64_t zip_declared_expanded_bytes(const fs::path& path, uint64_t size) {
    if (size < 22) return 0;
    std::ifstream in(path, std::ios::binary);
    const auto tail_size = size_t(std::min<uint64_t>(size, 65557));
    std::vector<unsigned char> tail(tail_size);
    if (!in.seekg(std::streamoff(size - tail_size)) ||
        !in.read(reinterpret_cast<char*>(tail.data()), tail_size)) return 0;
    auto u16 = [](const unsigned char* p) { return unsigned(p[0]) | (unsigned(p[1]) << 8); };
    auto u32 = [&](const unsigned char* p) { return uint64_t(u16(p)) | (uint64_t(u16(p + 2)) << 16); };
    for (size_t i = tail_size - 22;; --i) {
        const auto* e = tail.data() + i;
        if (u32(e) == 0x06054b50 && i + 22 + u16(e + 20) == tail_size) {
            const auto count = u16(e + 10);
            const auto offset = u32(e + 16), length = u32(e + 12);
            if (u16(e + 4) || u16(e + 6) || u16(e + 8) != count || count == 65535 ||
                offset + length > size - tail_size + i || !in.seekg(std::streamoff(offset))) return 0;
            uint64_t used = 0, total = 0;
            for (unsigned n = 0; n < count; ++n) {
                throw_if_cancelled();
                unsigned char entry[46];
                if (length - used < sizeof(entry) || !in.read(reinterpret_cast<char*>(entry), sizeof(entry)) ||
                    u32(entry) != 0x02014b50 || u32(entry + 24) == UINT32_MAX) return 0;
                const auto skip = u16(entry + 28) + u16(entry + 30) + u16(entry + 32);
                used += sizeof(entry) + skip;
                if (used > length || !in.seekg(skip, std::ios::cur)) return 0;
                total = memory::add(total, u32(entry + 24));
            }
            return total;
        }
        if (i == 0) break;
    }
    return 0;
}

void read_document_owned(const fs::path& input, const Json& settings, const OwnedPageConsumer& consume,
                         const DocumentReadHooks& hooks) {
    throw_if_cancelled();
    const auto checked_consume = [&](int page, Image&& image, MemoryLease lease) {
        throw_if_cancelled();
        if (lease) lease.shrink(hooks.decoded_page_bytes(image.width, image.height));
        consume(page, std::move(image), std::move(lease));
        throw_if_cancelled();
    };
    const fs::path source = fs::absolute(input);
    if (!fs::is_regular_file(source)) throw std::runtime_error("input is not a regular file");
    std::string ext = source.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    const uint64_t max_pixels = settings.value("max_pixels", uint64_t(40000000));
    if (std::set<std::string>{".png", ".jpg", ".jpeg", ".bmp", ".ppm", ".pgm", ".tga"}.count(ext)) {
        if (hooks.page_count) hooks.page_count(1);
        const auto limits = image_file_limits(settings);
        auto lease = [&] {
            if (!hooks.page) return MemoryLease{};
            const auto [w, h] = read_image_dimensions(source, limits);
            return hooks.page(w, h, false, fs::file_size(source));
        }();
        checked_consume(1, Image::load(source, limits), std::move(lease));
        return;
    }
    if (ext == ".tif" || ext == ".tiff") {
        read_tiff_owned(source, settings, checked_consume, hooks); return;
    }
    if (!supports_input_extension(ext)) throw std::runtime_error("unsupported input extension: " + ext);
    TempDir temp;
    fs::path pdf = source;
    int timeout = settings.value("timeout_seconds", 120);
    if (ext != ".pdf") {
        auto conversion = hooks.input ? hooks.input(true, fs::file_size(source)) : MemoryLease{};
        pdf = temp.path / "input.pdf";
        if (ext == ".epub" || ext == ".ofd") {
            const std::string key = ext == ".epub" ? "ebook_convert" : "ofd_converter";
            const std::string executable = settings.value(key,
                ext == ".epub" ? "ebook-convert" : "omniocr-ofd-to-pdf");
            try {
                run_process({executable, source.string(), pdf.string()}, timeout);
            } catch (const std::exception& e) {
                throw std::runtime_error(ext + " conversion failed (document." + key + "): " + e.what());
            }
        } else {
            fs::path local = temp.path / ("input" + ext);
            if (ext == ".csv") {
                local = temp.path / "input.html";
                csv_to_html(source, local, settings);
            } else if (ext == ".html" || ext == ".htm") {
                // Preserve relative images/styles for path-based HTML inputs.
                local = source;
                pdf = temp.path / (source.stem().string() + ".pdf");
            } else fs::copy_file(source, local);
            run_process({settings.value("soffice", "soffice"),
                         "-env:UserInstallation=file://" + (temp.path / "profile").string(),
                         "--headless", "--nologo", "--nodefault", "--norestore", "--convert-to", "pdf",
                         "--outdir", temp.path.string(), local.string()}, timeout);
        }
        // A successful exit is not proof that the converter produced a document.
        if (!fs::is_regular_file(pdf) || fs::file_size(pdf) == 0)
            throw std::runtime_error("conversion produced no PDF for " + ext +
                                     " (check converter, encryption, IRM, corruption and fonts)");
    }
    const auto pdf_bytes = hooks.page ? fs::file_size(pdf) : 0;
    auto probe = hooks.input ? hooks.input(false, pdf_bytes) : MemoryLease{};
    const auto info = run_process({settings.value("pdfinfo", "pdfinfo"), pdf.string()}, timeout);
    std::smatch match;
    if (!std::regex_search(info, match, std::regex(R"((?:^|\n)Pages:\s+(\d+))")))
        throw std::runtime_error("cannot determine PDF page count");
    const int count = std::stoi(match[1]);
    if (count <= 0 || count > settings.value("max_pages", 1000)) throw std::runtime_error("PDF page count exceeds limit");
    if (hooks.page_count) hooks.page_count(count);
    const auto sizes = run_process({settings.value("pdfinfo", "pdfinfo"), "-f", "1", "-l", std::to_string(count), pdf.string()}, timeout);
    const std::regex size_pattern(R"(Page\s+(\d+)\s+size:\s+([0-9.]+)\s+x\s+([0-9.]+)\s+pts)");
    std::map<int, std::array<double, 2>> dimensions;
    for (std::sregex_iterator it(sizes.begin(), sizes.end(), size_pattern), end; it != end; ++it)
        dimensions[std::stoi((*it)[1])] = {std::stod((*it)[2]), std::stod((*it)[3])};
    probe = {};
    for (int page = 1; page <= count; ++page) {
        throw_if_cancelled();
        const auto prefix = temp.path / "page";
        const auto dim = dimensions.find(page);
        if (dim == dimensions.end()) throw std::runtime_error("cannot determine PDF page dimensions");
        const auto [width, height] = dim->second;
        if (width <= 0 || height <= 0 || !std::isfinite(width) || !std::isfinite(height))
            throw std::runtime_error("invalid PDF page dimensions");
        const auto edge = std::max(width, height);
        const int dpi = settings.value("dpi", 150);
        const int max_edge = int(std::sqrt(double(max_pixels)));
        std::vector<std::string> args{settings.value("pdftoppm", "pdftoppm"), "-f", std::to_string(page), "-l", std::to_string(page),
                                      "-singlefile", "-r", std::to_string(dpi)};
        // -scale-to always rescales, including upscaling: use it only above the cap.
        const auto scale = std::min(dpi / 72.0, max_edge / edge);
        if (edge * dpi / 72.0 > max_edge) {
            args.push_back("-scale-to"); args.push_back(std::to_string(max_edge));
        }
        args.push_back(pdf.string()); args.push_back(prefix.string());
        auto lease = hooks.page ? hooks.page(int(std::ceil(width * scale)) + 2,
            int(std::ceil(height * scale)) + 2, true, pdf_bytes) : MemoryLease{};
        run_process(args, timeout);
        const fs::path ppm = prefix.string() + ".ppm";
        if (lease) {
            // Recheck the actual renderer output before the in-process decode.
            const auto [w, h] = read_image_dimensions(ppm, ImageLimits{max_pixels});
            lease.require_at_least(hooks.decode_workspace_bytes(w, h));
        }
        auto image = Image::load(ppm, max_pixels);
        fs::remove(ppm);
        checked_consume(page, std::move(image), std::move(lease));
    }
}
void read_document(const fs::path& input, const Json& settings,
                   const std::function<void(int, const Image&)>& consume) {
    read_document_owned(input, settings, [&](int number, Image&& image, MemoryLease) { consume(number, image); });
}
} // namespace omniocr
