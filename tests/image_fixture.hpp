#pragma once

// Hand-built JPEG fixtures: an EXIF-only image (date + GPS, no pixels) and
// a real 64x64 gradient, shared by the image and plugin test suites.
#include <string>
#include <vector>

#include <ether/image/image.hpp>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#include <stb_image.h>
#include <stb_image_write.h>
#pragma GCC diagnostic pop

namespace image_fixture {

namespace {

namespace image = ether::image;
using Byte = std::byte;
const auto b = [](unsigned char c) { return static_cast<Byte>(c); };

struct blob {
    std::vector<Byte> data;
    void u16(std::uint16_t v) {
        data.push_back(b(static_cast<unsigned char>(v & 0xFF)));
        data.push_back(b(static_cast<unsigned char>(v >> 8)));
    }
    void u32(std::uint32_t v) {
        for (int shift = 0; shift <= 24; shift += 8) {
            data.push_back(b(static_cast<unsigned char>((v >> shift) & 0xFF)));
        }
    }
    void tag(std::uint16_t id, std::uint16_t type, std::uint32_t count, std::uint32_t value) {
        u16(id);
        u16(type);
        u32(count);
        u32(value);
    }
    void padded(const std::string& s, std::size_t w) {
        for (char c : s) {
            data.push_back(b(static_cast<unsigned char>(c)));
        }
        for (std::size_t i = s.size(); i < w; ++i) {
            data.push_back(b(0));
        }
    }
    void rational(std::uint32_t num, std::uint32_t den) {
        u32(num);
        u32(den);
    }
};

// Little-endian TIFF/EXIF block wrapped in a JPEG APP1 segment. Offsets are
// computed from the actual string widths (EXIF strings carry their own
// nul-terminated lengths, not a fixed 12).
std::vector<Byte> exif_jpeg(const std::string& make, const std::string& model,
                            const std::string& taken, bool south, bool west) {
    const auto width = [](const std::string& s) { return std::max<std::size_t>(s.size() + 1, 8); };
    const std::size_t make_w = width(make), model_w = width(model), taken_w = width(taken);

    const std::uint32_t kMake = 74;
    const std::uint32_t kModel = kMake + static_cast<std::uint32_t>(make_w);
    const std::uint32_t kDateTime = kModel + static_cast<std::uint32_t>(model_w);
    const std::uint32_t kExifIfd = kDateTime + 20; // 2 + 1*12 + 4
    const std::uint32_t kTaken = kExifIfd + 18;
    const std::uint32_t kGpsIfd = kTaken + static_cast<std::uint32_t>(taken_w);
    const std::uint32_t kLat = kGpsIfd + 54; // 2 + 4*12 + 4
    const std::uint32_t kLon = kLat + 24;

    blob tiff;
    tiff.data.push_back(b('I'));
    tiff.data.push_back(b('I'));
    tiff.u16(42);
    tiff.u32(8);

    tiff.u16(5);                                                      // IFD0 entries
    tiff.tag(0x010F, 2, static_cast<std::uint32_t>(make_w), kMake);   // Make
    tiff.tag(0x0110, 2, static_cast<std::uint32_t>(model_w), kModel); // Model
    tiff.tag(0x8769, 4, 1, kExifIfd);                                 // Exif IFD pointer
    tiff.tag(0x8825, 4, 1, kGpsIfd);                                  // GPS IFD pointer
    tiff.tag(0x0132, 2, 20, kDateTime);                               // DateTime
    tiff.u32(0);                                                      // no next IFD
    tiff.padded(make, make_w);
    tiff.padded(model, model_w);
    tiff.padded("2020:01:01 00:00:00", 20);

    tiff.u16(1); // Exif IFD entries
    tiff.tag(0x9003, 2, static_cast<std::uint32_t>(taken_w), kTaken);
    tiff.u32(0);
    tiff.padded(taken, taken_w);

    tiff.u16(4);                                // GPS IFD entries
    tiff.tag(1, 2, 2, south ? 0x0053 : 0x004E); // lat ref
    tiff.tag(2, 5, 3, kLat);
    tiff.tag(3, 2, 2, west ? 0x0057 : 0x0045); // lon ref
    tiff.tag(4, 5, 3, kLon);
    tiff.u32(0);
    tiff.rational(33, 1);
    tiff.rational(51, 1);
    tiff.rational(20, 1);
    tiff.rational(84, 1);
    tiff.rational(23, 1);
    tiff.rational(30, 1);

    std::vector<Byte> jpeg;
    jpeg.push_back(b(0xFF));
    jpeg.push_back(b(0xD8));
    jpeg.push_back(b(0xFF));
    jpeg.push_back(b(0xE1));
    const auto seg_len = static_cast<std::uint16_t>(tiff.data.size() + 8);
    jpeg.push_back(b(static_cast<unsigned char>(seg_len >> 8)));
    jpeg.push_back(b(static_cast<unsigned char>(seg_len & 0xFF)));
    for (char c : std::string{"Exif\0\0", 6}) {
        jpeg.push_back(b(static_cast<unsigned char>(c)));
    }
    jpeg.insert(jpeg.end(), tiff.data.begin(), tiff.data.end());
    jpeg.push_back(b(0xFF));
    jpeg.push_back(b(0xD9));
    return jpeg;
}

// 64x64 gradient JPEG via the same stb the server links.
std::vector<Byte> tiny_jpeg() {
    std::vector<unsigned char> pixels(64 * 64 * 3);
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 64; ++x) {
            const std::size_t i =
                (static_cast<std::size_t>(y) * 64U + static_cast<std::size_t>(x)) * 3U;
            pixels[i] = static_cast<unsigned char>(x * 4);
            pixels[i + 1] = static_cast<unsigned char>(y * 4);
            pixels[i + 2] = 0xE3;
        }
    }
    const auto sink = [](void* context, void* data, int size) {
        auto* target = static_cast<std::vector<Byte>*>(context);
        const auto* bytes = static_cast<const Byte*>(data);
        target->insert(target->end(), bytes, bytes + static_cast<std::size_t>(size));
    };
    std::vector<Byte> out;
    stbi_write_jpg_to_func(sink, &out, 64, 64, 3, pixels.data(), 90);
    return out;
}

} // namespace

} // namespace image_fixture
