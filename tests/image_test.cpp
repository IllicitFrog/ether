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
}
