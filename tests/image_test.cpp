#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>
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
}
