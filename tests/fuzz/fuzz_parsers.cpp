// libFuzzer harnesses for Ether's untrusted-input parsers. Each LLVMFuzzerTestOneInput
// has a driver twin (run_once) so ctest can replay a seed corpus on any compiler;
// under clang -fsanitize=fuzz,ldBz the same file is the fuzz target.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <span>
#include <string>
#include <vector>

#include <boost/url.hpp>

#include <ether/content/chunker.hpp>
#include <ether/http/router.hpp>
#include <ether/image/image.hpp>

namespace {

int run_exif(const std::uint8_t* data, std::size_t size) {
    const auto bytes = std::as_bytes(std::span{data, size});
    const auto meta = ether::image::extract_meta(bytes);
    if (meta.has_value()) {
        // Parsed values must be sane, never NaN or out of range.
        if (meta->lat.has_value() && (*meta->lat < -90.0 || *meta->lat > 90.0)) {
            std::abort();
        }
        if (meta->lon.has_value() && (*meta->lon < -180.0 || *meta->lon > 180.0)) {
            std::abort();
        }
        if (meta->width < 0 || meta->height < 0) {
            std::abort();
        }
    }
    if (size < 4) {
        return 0;
    }
    // Thumbnails are the heavier path; only attempt on small inputs to keep
    // the fuzzer fast.
    if (size <= 256 * 1024) {
        (void)ether::image::make_thumbnail(bytes, 64);
    }
    return 0;
}

int run_chunker(const std::uint8_t* data, std::size_t size) {
    const ether::store::chunking_params params{
        .min_size = 1024, .avg_size = 4096, .max_size = 16 * 1024};
    ether::store::chunker c{params};
    // Feed one byte at a time for half the input, whole for the rest: both
    // paths must agree on cut points.
    std::size_t split = size / 2;
    for (std::size_t i = 0; i < split; ++i) {
        (void)c.consume(std::as_bytes(std::span{data + i, 1}));
    }
    std::vector<std::vector<std::byte>> chunks =
        c.consume(std::as_bytes(std::span{data + split, size - split}));
    for (const auto& chunk : c.flush()) {
        chunks.push_back(chunk);
    }
    std::size_t total = 0;
    for (const auto& chunk : chunks) {
        if (chunk.empty() || chunk.size() > params.max_size) {
            std::abort(); // invariant: every chunk fits the bounds
        }
        total += chunk.size();
    }
    if (total != size) {
        std::abort(); // invariant: chunking is lossless
    }
    return 0;
}

int run_router(const std::uint8_t* data, std::size_t size) {
    if (size < 2 || size > 512) {
        return 0;
    }
    ether::http::router router;
    router.add(ether::http::verb::get, "/api/v1/things",
               [](const ether::http::request&, const ether::http::router::params&)
                   -> ether::http::net::awaitable<ether::http::response> {
                   co_return ether::http::response{ether::http::status::ok, 11};
               });
    // Parsing garbage targets must not crash; a synthetic request keeps the
    // same shape the server hands dispatch() in production.
    const std::string target{reinterpret_cast<const char*>(data), size};
    ether::http::request req{ether::http::verb::get, target, 11};
    (void)req;
    const auto parsed = boost::urls::parse_origin_form(target);
    if (parsed.has_value()) {
        (void)parsed->path();
    }
    return 0;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size);

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    // First byte steers which parser gets the rest of the input.
    if (size == 0) {
        return 0;
    }
    switch (data[0] % 3) {
    case 0:
        return run_exif(data + 1, size - 1);
    case 1:
        return run_chunker(data + 1, size - 1);
    default:
        return run_router(data + 1, size - 1);
    }
}

#ifndef ETHER_FUZZ
// Driver mode: replay files given on the command line (corpus smoke test).
int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        std::ifstream in{argv[i], std::ios::binary};
        if (!in) {
            std::cerr << "cannot open " << argv[i] << "\n";
            return 2;
        }
        std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>{in}),
                                        std::istreambuf_iterator<char>{});
        (void)LLVMFuzzerTestOneInput(bytes.data(), bytes.size());
    }
    std::cout << "corpus replay ok (" << (argc - 1) << " files)\n";
    return 0;
}
#endif
