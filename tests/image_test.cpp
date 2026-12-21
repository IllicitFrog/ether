#include <array>
#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
#include <cstdlib>
#include <vector>

#include <ether/image/image.hpp>

#include "image_fixture.hpp"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#include <stb_image.h>
#include <stb_image_write.h>
#pragma GCC diagnostic pop

namespace image = ether::image;
using image_fixture::b;
using image_fixture::Byte;

namespace {

// Decodes as RGB and samples by pixel — geometric tests trace corners, with a
// tolerance for JPEG lossiness on smooth gradients.
struct decoded {
    std::vector<unsigned char> pixels;
    int w{0};
    int h{0};
};

decoded decode_rgb(const std::vector<Byte>& bytes) {
    int w = 0;
    int h = 0;
    int comp = 0;
    stbi_uc* raw = stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(bytes.data()),
                                         static_cast<int>(bytes.size()), &w, &h, &comp, 3);
    REQUIRE(raw != nullptr);
    decoded d;
    d.w = w;
    d.h = h;
    d.pixels.assign(raw, raw + static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3U);
    stbi_image_free(raw);
    return d;
}

std::array<int, 3> at(const decoded& d, int x, int y) {
    const std::size_t i = (static_cast<std::size_t>(y) * static_cast<std::size_t>(d.w) +
                           static_cast<std::size_t>(x)) *
                          3U;
    return {d.pixels[i], d.pixels[i + 1], d.pixels[i + 2]};
}

bool near(int actual, int expected) {
    return std::abs(actual - expected) <= 16;
}

} // namespace
TEST_CASE("exif metadata extraction") {
    SECTION("reads make, model, date and gps") {
        const auto jpeg =
            image_fixture::exif_jpeg("TestCam", "Model X", "2026:12:07 10:30:00", false, false);
        const auto meta = image::extract_meta(jpeg);
        REQUIRE(meta.has_value());
        CHECK(meta->make == "TestCam");
        CHECK(meta->model == "Model X");
        CHECK(meta->taken_at == "2026:12:07 10:30:00");
        REQUIRE(meta->lat.has_value());
        REQUIRE(meta->lon.has_value());
        CHECK(*meta->lat == Catch::Approx(33.855555).epsilon(0.001));
        CHECK(*meta->lon == Catch::Approx(84.383333).epsilon(0.001));
    }

    SECTION("southern and western hemispheres negate") {
        const auto jpeg = image_fixture::exif_jpeg("T", "M", "2026:01:01 00:00:00", true, true);
        const auto meta = image::extract_meta(jpeg);
        REQUIRE(meta.has_value());
        REQUIRE(meta->lat.has_value());
        CHECK(*meta->lat < 0);
        CHECK(*meta->lon < 0);
    }

    SECTION("non-image bytes are rejected") {
        const std::vector<Byte> noise(64, b(0xAB));
        CHECK_FALSE(image::extract_meta({noise.data(), noise.size()}).has_value());
    }

    SECTION("webp headers report dimensions without EXIF fields") {
        const auto meta = image::extract_meta(image_fixture::rect_webp(64, 32));
        REQUIRE(meta.has_value());
        CHECK(meta->width == 64);
        CHECK(meta->height == 32);
        CHECK(meta->make.empty());
        CHECK(meta->taken_at.empty());
        const std::vector<Byte> junk{b('R'), b('I'), b('F'), b('F'), b(0),   b(0),
                                     b(0),   b(0),   b('W'), b('E'), b('B'), b('P')};
        CHECK_FALSE(image::extract_meta({junk.data(), junk.size()}).has_value());
    }
}

TEST_CASE("thumbnail generation") {
    SECTION("scales to the long edge and stays decodable") {
        const auto jpeg = image_fixture::tiny_jpeg();
        REQUIRE(!jpeg.empty());
        const auto thumb = image::make_thumbnail(jpeg, 32);
        REQUIRE(thumb.has_value());
        CHECK(thumb->size() < jpeg.size());
        int w = 0;
        int h = 0;
        int comp = 0;
        REQUIRE(stbi_info_from_memory(reinterpret_cast<const stbi_uc*>(thumb->data()),
                                      static_cast<int>(thumb->size()), &w, &h, &comp) != 0);
        CHECK(w <= 32);
        CHECK(h <= 32);
    }

    SECTION("garbage is not decodable") {
        const std::vector<Byte> noise(64, b(0x00));
        CHECK_FALSE(image::make_thumbnail({noise.data(), noise.size()}, 32).has_value());
    }

    SECTION("absurd declared dimensions are refused before decoding") {
        // A valid PNG header declaring 65536x65536 RGB (12 GiB decoded): the
        // header is well-formed, so only a dimension guard stops the
        // allocation. CRC32 over "IHDR" + the 13-byte data, standard poly.
        const auto crc32 = [](const Byte* data, std::size_t size) {
            std::uint32_t crc = 0xFFFFFFFFu;
            for (std::size_t i = 0; i < size; ++i) {
                crc ^= std::to_integer<unsigned>(data[i]);
                for (int bit = 0; bit < 8; ++bit) {
                    crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
                }
            }
            return ~crc;
        };
        std::vector<Byte> png{b(0x89), b(0x50), b(0x4E), b(0x47), b(0x0D), b(0x0A),
                              b(0x1A), b(0x0A), b(0x00), b(0x00), b(0x00), b(0x0D)};
        const auto put32 = [&png](std::uint32_t value) {
            png.push_back(b(static_cast<unsigned char>(value >> 24)));
            png.push_back(b(static_cast<unsigned char>(value >> 16)));
            png.push_back(b(static_cast<unsigned char>(value >> 8)));
            png.push_back(b(static_cast<unsigned char>(value)));
        };
        const std::size_t type_at = png.size();
        for (const char c : std::string_view{"IHDR"}) {
            png.push_back(b(static_cast<unsigned char>(c)));
        }
        put32(65536);        // width
        put32(65536);        // height
        png.push_back(b(8)); // bit depth
        png.push_back(b(2)); // color type: truecolor RGB
        png.push_back(b(0)); // compression
        png.push_back(b(0)); // filter
        png.push_back(b(0)); // interlace
        put32(crc32(png.data() + type_at, 17));
        CHECK_FALSE(image::make_thumbnail({png.data(), png.size()}, 32).has_value());
    }

    SECTION("webp decodes and scales like the other formats") {
        // Recipya exports and scraped covers arrive as webp; stb cannot read
        // them, the libwebp branch must.
        const auto webp = image_fixture::rect_webp(64, 64);
        REQUIRE(!webp.empty());
        const auto thumb = image::make_thumbnail(webp, 32);
        REQUIRE(thumb.has_value());
        int w = 0;
        int h = 0;
        int comp = 0;
        REQUIRE(stbi_info_from_memory(reinterpret_cast<const stbi_uc*>(thumb->data()),
                                      static_cast<int>(thumb->size()), &w, &h, &comp) != 0);
        CHECK(w <= 32);
        CHECK(h <= 32);
        // Small enough that the target keeps it square.
        CHECK(w == h);
    }

    SECTION("webp garbage is not decodable") {
        std::vector<Byte> junk{b('R'), b('I'), b('F'), b('F'), b(0),   b(0),
                               b(0),   b(0),   b('W'), b('E'), b('B'), b('P')};
        for (int i = 0; i < 16; ++i) {
            junk.push_back(b(0x11));
        }
        CHECK_FALSE(image::make_thumbnail({junk.data(), junk.size()}, 32).has_value());
    }

    SECTION("absurd webp dimensions are refused before decoding") {
        // RIFF/WEBP container with a VP8X header declaring 16384x16384 (~268
        // MP): WebPGetInfo parses the canvas size without touching pixels, so
        // the dimension guard must stop it first.
        std::vector<Byte> huge;
        const auto put32 = [&huge](std::uint32_t value) {
            for (int shift = 0; shift <= 24; shift += 8) {
                huge.push_back(b(static_cast<unsigned char>((value >> shift) & 0xFF)));
            }
        };
        const auto put24 = [&huge](std::uint32_t value) {
            huge.push_back(b(static_cast<unsigned char>(value & 0xFF)));
            huge.push_back(b(static_cast<unsigned char>((value >> 8) & 0xFF)));
            huge.push_back(b(static_cast<unsigned char>((value >> 16) & 0xFF)));
        };
        huge.insert(huge.end(), {b('R'), b('I'), b('F'), b('F')});
        put32(4 + 8 + 10); // riff size: "WEBP" + VP8X header + payload
        huge.insert(huge.end(), {b('W'), b('E'), b('B'), b('P'), b('V'), b('P'), b('8'), b('X')});
        put32(10);    // VP8X payload size
        put32(0);     // flags
        put24(16383); // canvas width - 1
        put24(16383); // canvas height - 1
        CHECK_FALSE(image::make_thumbnail({huge.data(), huge.size()}, 32).has_value());
    }

    SECTION("exif orientation bakes sideways pixels upright") {
        // Stored 32x64 with orientation 6 (rotate 90° CW to display): the
        // thumb must come out landscape, not sideways-portrait.
        const auto sideways = image_fixture::oriented_jpeg(32, 64, 6);
        const auto thumb = image::make_thumbnail(sideways, 256);
        REQUIRE(thumb.has_value());
        int w = 0;
        int h = 0;
        int comp = 0;
        REQUIRE(stbi_info_from_memory(reinterpret_cast<const stbi_uc*>(thumb->data()),
                                      static_cast<int>(thumb->size()), &w, &h, &comp) != 0);
        CHECK(w > h);
        // Same image without the tag stays portrait.
        const auto upright = image::make_thumbnail(image_fixture::rect_jpeg(32, 64), 256);
        REQUIRE(upright.has_value());
        REQUIRE(stbi_info_from_memory(reinterpret_cast<const stbi_uc*>(upright->data()),
                                      static_cast<int>(upright->size()), &w, &h, &comp) != 0);
        CHECK(h > w);
    }
}

TEST_CASE("exif orientation parsing") {
    SECTION("absent tag reads as upright") {
        CHECK(image::exif_orientation(image_fixture::tiny_jpeg()) == 1);
        CHECK(image::exif_orientation(
                  image_fixture::exif_jpeg("C", "M", "2026:01:01 00:00:00", false, false)) == 1);
    }

    SECTION("orientation tag is read") {
        const auto jpeg = image_fixture::oriented_jpeg(32, 64, 8);
        CHECK(image::exif_orientation(jpeg) == 8);
    }

    SECTION("extract_meta reports displayed dimensions for sideways photos") {
        const auto meta = image::extract_meta(image_fixture::oriented_jpeg(32, 64, 6));
        REQUIRE(meta.has_value());
        CHECK(meta->width == 64);
        CHECK(meta->height == 32);
    }

    SECTION("real-pixel jpeg keeps capture data readable") {
        // exif_photo_jpeg splices the EXIF segment after a real JFIF body —
        // the walk must still find it past the APP0 the encoder writes.
        const auto meta = image::extract_meta(image_fixture::exif_photo_jpeg(
            32, 64, "TestCam", "X-100", "2026:12:08 09:30:00", false, false));
        REQUIRE(meta.has_value());
        CHECK(meta->taken_at == "2026:12:08 09:30:00");
        CHECK(meta->make == "TestCam");
        CHECK(meta->width == 32);
        CHECK(meta->height == 64);
    }
}

TEST_CASE("webp rotate, crop and exif chunk") {
    // stb cannot decode webp output, so pixel assertions decode via libwebp.
    const auto decode_webp_rgba = [](const std::vector<Byte>& bytes) {
        int w = 0;
        int h = 0;
        uint8_t* raw =
            WebPDecodeRGBA(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), &w, &h);
        REQUIRE(raw != nullptr);
        decoded d;
        d.w = w;
        d.h = h;
        d.pixels.assign(raw, raw + static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4U);
        WebPFree(raw);
        return d;
    };

    SECTION("lossless webp rotates with exact pixels and stays lossless") {
        const auto edited =
            image::edit_image(image_fixture::lossless_webp(32, 64), 1, std::nullopt);
        REQUIRE(edited.has_value());
        CHECK(edited->width == 64);
        CHECK(edited->height == 32);
        const std::string_view out{reinterpret_cast<const char*>(edited->bytes.data()),
                                   edited->bytes.size()};
        CHECK(out.substr(0, 4) == "RIFF");
        CHECK(out.substr(8, 4) == "WEBP");
        CHECK(out.substr(12, 4) == "VP8L"); // lossless in, lossless out
        const auto img = decode_webp_rgba(edited->bytes);
        // dst(dx,dy) = src(dy, 63-dx); blue and alpha are constants, so the
        // gradient corners pin the geometry exactly.
        const auto px = [&img](int x, int y) {
            return (static_cast<std::size_t>(y) * static_cast<std::size_t>(img.w) +
                    static_cast<std::size_t>(x)) *
                   4U;
        };
        CHECK(at(img, 0, 0) == std::array<int, 3>{0, 252, 227});
        CHECK(img.pixels[px(63, 0) + 1] == 0);
        CHECK(img.pixels[px(63, 31)] == 124);
        CHECK(img.pixels[px(5, 5) + 3] == 255);
    }

    SECTION("lossy webp keeps its class through an edit") {
        const auto edited = image::edit_image(image_fixture::rect_webp(48, 32), 1, std::nullopt);
        REQUIRE(edited.has_value());
        const std::string_view out{reinterpret_cast<const char*>(edited->bytes.data()),
                                   edited->bytes.size()};
        CHECK(out.substr(12, 4) == "VP8 ");
        int w = 0;
        int h = 0;
        REQUIRE(WebPGetInfo(reinterpret_cast<const uint8_t*>(edited->bytes.data()),
                            edited->bytes.size(), &w, &h) != 0);
        CHECK(w == 32);
        CHECK(h == 48);
    }

    SECTION("crop cuts the requested window") {
        const auto edited = image::edit_image(image_fixture::lossless_webp(32, 64), 0,
                                              image::crop_rect{.x = 8, .y = 16, .w = 16, .h = 16});
        REQUIRE(edited.has_value());
        CHECK(edited->width == 16);
        CHECK(edited->height == 16);
        const auto img = decode_webp_rgba(edited->bytes);
        // dst(0,0) = src(8,16): red 32, green 64 — exact under lossless.
        CHECK(at(img, 0, 0) == std::array<int, 3>{32, 64, 227});
    }

    SECTION("exif chunk orientation bakes upright in thumbnails") {
        const auto sideways = image_fixture::exif_webp(
            image_fixture::lossless_webp(32, 64), "TestCam", "X-100", "2026:12:07 10:30:00", 6);
        CHECK(image::exif_orientation(sideways) == 6);
        const auto thumb = image::make_thumbnail(sideways, 256);
        REQUIRE(thumb.has_value());
        int w = 0;
        int h = 0;
        int comp = 0;
        REQUIRE(stbi_info_from_memory(reinterpret_cast<const stbi_uc*>(thumb->data()),
                                      static_cast<int>(thumb->size()), &w, &h, &comp) != 0);
        CHECK(w > h); // stored portrait, displayed landscape
    }

    SECTION("extract_meta reads capture data from the exif chunk") {
        const auto meta = image::extract_meta(image_fixture::exif_webp(
            image_fixture::lossless_webp(32, 64), "TestCam", "X-100", "2026:12:07 10:30:00", 6));
        REQUIRE(meta.has_value());
        CHECK(meta->make == "TestCam");
        CHECK(meta->model == "X-100");
        CHECK(meta->taken_at == "2026:12:07 10:30:00");
        CHECK(meta->width == 64); // orientation 6 swaps displayed dims
        CHECK(meta->height == 32);
    }
}

TEST_CASE("image editing (rotate and crop)") {
    SECTION("one quarter turn rotates the gradient clockwise") {
        const auto edited = image::edit_image(image_fixture::rect_jpeg(32, 64), 1, std::nullopt);
        REQUIRE(edited.has_value());
        CHECK(edited->width == 64);
        CHECK(edited->height == 32);
        const auto img = decode_rgb(edited->bytes);
        CHECK(img.w == 64);
        CHECK(img.h == 32);
        // dst(dx,dy) = src(dy, 63-dx): the top row carries the bottom source row.
        const auto top_left = at(img, 0, 0);       // src(0,63): red 0, green 252
        const auto top_right = at(img, 63, 0);     // src(0,0): red 0, green 0
        const auto bottom_right = at(img, 63, 31); // src(31,0): red 124, green 0
        CHECK(near(top_left[0], 0));
        CHECK(near(top_left[1], 252));
        CHECK(near(top_right[1], 0));
        CHECK(near(bottom_right[0], 124));
        CHECK(near(bottom_right[1], 0));
    }

    SECTION("two quarter turns flip both axes") {
        const auto edited = image::edit_image(image_fixture::rect_jpeg(32, 64), 2, std::nullopt);
        REQUIRE(edited.has_value());
        CHECK(edited->width == 32);
        CHECK(edited->height == 64);
        const auto img = decode_rgb(edited->bytes);
        const auto bottom_right = at(img, 31, 63); // src(0,0)
        CHECK(near(bottom_right[0], 0));
        CHECK(near(bottom_right[1], 0));
    }

    SECTION("four turns wrap to none") {
        const auto edited = image::edit_image(image_fixture::rect_jpeg(32, 64), 4, std::nullopt);
        REQUIRE(edited.has_value());
        CHECK(edited->width == 32);
        CHECK(edited->height == 64);
        const auto img = decode_rgb(edited->bytes);
        const auto top_left = at(img, 0, 0); // src(0,0)
        CHECK(near(top_left[0], 0));
        CHECK(near(top_left[1], 0));
    }

    SECTION("crop cuts the requested window") {
        const auto edited = image::edit_image(image_fixture::rect_jpeg(32, 64), 0,
                                              image::crop_rect{.x = 8, .y = 16, .w = 16, .h = 16});
        REQUIRE(edited.has_value());
        CHECK(edited->width == 16);
        CHECK(edited->height == 16);
        const auto img = decode_rgb(edited->bytes);
        const auto top_left = at(img, 0, 0);       // src(8,16): red 32, green 64
        const auto bottom_right = at(img, 15, 15); // src(23,31): red 92, green 124
        CHECK(near(top_left[0], 32));
        CHECK(near(top_left[1], 64));
        CHECK(near(bottom_right[0], 92));
        CHECK(near(bottom_right[1], 124));
    }

    SECTION("an out-of-bounds crop clamps instead of failing") {
        const auto edited =
            image::edit_image(image_fixture::rect_jpeg(32, 64), 0,
                              image::crop_rect{.x = 30, .y = 60, .w = 100, .h = 100});
        REQUIRE(edited.has_value());
        CHECK(edited->width == 2);
        CHECK(edited->height == 4);
    }

    SECTION("rotation and crop compose") {
        // Rotate 90° CW (64x32), then crop the middle square-ish band.
        const auto edited = image::edit_image(image_fixture::rect_jpeg(32, 64), 1,
                                              image::crop_rect{.x = 0, .y = 0, .w = 32, .h = 32});
        REQUIRE(edited.has_value());
        CHECK(edited->width == 32);
        CHECK(edited->height == 32);
        const auto img = decode_rgb(edited->bytes);
        // dst(0,0) = src(0, 63): green 252 — the bottom source row is now the top.
        CHECK(near(at(img, 0, 0)[1], 252));
    }

    SECTION("orientation 6 comes out upright without user rotation") {
        const auto edited =
            image::edit_image(image_fixture::oriented_jpeg(32, 64, 6), 0, std::nullopt);
        REQUIRE(edited.has_value());
        CHECK(edited->width == 64);
        CHECK(edited->height == 32);
        const auto img = decode_rgb(edited->bytes);
        CHECK(near(at(img, 0, 0)[1], 252)); // same trace as the plain quarter turn
    }

    SECTION("png keeps alpha through a rotation") {
        const auto edited = image::edit_image(image_fixture::tiny_png(), 1, std::nullopt);
        REQUIRE(edited.has_value());
        CHECK(edited->width == 16);
        CHECK(edited->height == 32);
        int w = 0;
        int h = 0;
        int comp = 0;
        stbi_uc* raw =
            stbi_load_from_memory(reinterpret_cast<const stbi_uc*>(edited->bytes.data()),
                                  static_cast<int>(edited->bytes.size()), &w, &h, &comp, 4);
        REQUIRE(raw != nullptr);
        // dst(dx,dy) = src(dy, 15-dx): output (10,10) maps to src(10,5) — the
        // translucent band; output (5,5) maps to src(5,10) — opaque.
        const std::size_t i = (static_cast<std::size_t>(10) * 16U + 10U) * 4U; // (10,10)
        CHECK(raw[i + 3] == 128); // translucent band; lossless format, exact
        const std::size_t j = (static_cast<std::size_t>(5) * 16U + 5U) * 4U; // (5,5)
        CHECK(raw[j + 3] == 255);                                            // opaque square
        stbi_image_free(raw);
    }

    SECTION("formats stb cannot re-encode are refused") {
        const std::vector<Byte> bmp(64, b(0x42)); // 'B' 'M' …
        CHECK_FALSE(image::edit_image(bmp, 1, std::nullopt).has_value());
        const std::vector<Byte> noise(64, b(0xAB));
        CHECK_FALSE(image::edit_image(noise, 1, std::nullopt).has_value());
    }
}
