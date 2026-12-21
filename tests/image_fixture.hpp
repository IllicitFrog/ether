#pragma once

// Hand-built image fixtures for the parser/transform tests and the
// native-spaces e2e suite: EXIF blocks (capture data, optional orientation),
// gradient JPEGs in several shapes, and a semi-transparent PNG.
#include <string>
#include <vector>

#include <ether/image/image.hpp>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#include <stb_image.h>
#include <stb_image_write.h>
#include <webp/decode.h>
#include <webp/encode.h>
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

// The TIFF/EXIF payload: Make/Model, DateTime, DateTimeOriginal, GPS lat/lon
// and an optional orientation (EXIF tag 0x0112; 1 = upright, 6 = rotate 90°
// CW to display, …). Offsets are computed from the actual string widths (EXIF
// strings carry their own nul-terminated lengths, not a fixed 12).
blob exif_tiff(const std::string& make, const std::string& model, const std::string& taken,
               bool south, bool west, int orientation = 1) {
    const auto width = [](const std::string& s) { return std::max<std::size_t>(s.size() + 1, 8); };
    const std::size_t make_w = width(make), model_w = width(model), taken_w = width(taken);
    const bool has_orient = orientation >= 1 && orientation <= 8;

    // IFD0 lives at TIFF offset 8; its data area starts after the entry table
    // (2 + entries*12 + 4), which grows when the orientation tag is present.
    const std::uint32_t ifd0_entries = 5 + (has_orient ? 1U : 0U);
    const std::uint32_t kMake = 8 + 2 + ifd0_entries * 12 + 4;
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

    tiff.u16(static_cast<std::uint16_t>(ifd0_entries));               // IFD0 entries
    tiff.tag(0x010F, 2, static_cast<std::uint32_t>(make_w), kMake);   // Make
    tiff.tag(0x0110, 2, static_cast<std::uint32_t>(model_w), kModel); // Model
    tiff.tag(0x8769, 4, 1, kExifIfd);                                 // Exif IFD pointer
    tiff.tag(0x8825, 4, 1, kGpsIfd);                                  // GPS IFD pointer
    tiff.tag(0x0132, 2, 20, kDateTime);                               // DateTime
    if (has_orient) {
        tiff.tag(0x0112, 3, 1, static_cast<std::uint32_t>(orientation)); // Orientation
    }
    tiff.u32(0); // no next IFD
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
    return tiff;
}

// Appends the APP1 segment that carries a TIFF/EXIF payload inside a JPEG;
// callers put it right after the SOI marker.
void append_exif_segment(std::vector<Byte>& jpeg, const std::vector<Byte>& tiff_data) {
    jpeg.push_back(b(0xFF));
    jpeg.push_back(b(0xE1));
    const auto seg_len = static_cast<std::uint16_t>(tiff_data.size() + 8);
    jpeg.push_back(b(static_cast<unsigned char>(seg_len >> 8)));
    jpeg.push_back(b(static_cast<unsigned char>(seg_len & 0xFF)));
    for (char c : std::string{"Exif\0\0", 6}) {
        jpeg.push_back(b(static_cast<unsigned char>(c)));
    }
    jpeg.insert(jpeg.end(), tiff_data.begin(), tiff_data.end());
}

[[maybe_unused]] std::vector<Byte> exif_jpeg(const std::string& make, const std::string& model,
                                             const std::string& taken, bool south, bool west,
                                             int orientation = 1) {
    std::vector<Byte> jpeg;
    jpeg.push_back(b(0xFF));
    jpeg.push_back(b(0xD8));
    append_exif_segment(jpeg, exif_tiff(make, model, taken, south, west, orientation).data);
    jpeg.push_back(b(0xFF));
    jpeg.push_back(b(0xD9));
    return jpeg;
}

// Gradient JPEG via the same stb the server links; the corner pixel carries a
// distinctive colour so geometric tests can trace where it lands.
[[maybe_unused]] std::vector<Byte> rect_jpeg(int width, int height) {
    std::vector<unsigned char> pixels(static_cast<std::size_t>(width) *
                                      static_cast<std::size_t>(height) * 3);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                                   static_cast<std::size_t>(x)) *
                                  3U;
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
    stbi_write_jpg_to_func(sink, &out, width, height, 3, pixels.data(), 90);
    return out;
}

// Lossless-encoded webp gradient: pixel-exact round-trips for the rotate and
// crop assertions a lossy encoding would blur.
[[maybe_unused]] std::vector<Byte> lossless_webp(int width, int height) {
    std::vector<unsigned char> pixels(static_cast<std::size_t>(width) *
                                      static_cast<std::size_t>(height) * 4);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                                   static_cast<std::size_t>(x)) *
                                  4U;
            pixels[i] = static_cast<unsigned char>(x * 4);
            pixels[i + 1] = static_cast<unsigned char>(y * 4);
            pixels[i + 2] = 0xE3;
            pixels[i + 3] = 0xFF;
        }
    }
    uint8_t* encoded = nullptr;
    const std::size_t size =
        WebPEncodeLosslessRGBA(pixels.data(), width, height, width * 4, &encoded);
    if (encoded == nullptr || size == 0) {
        return {};
    }
    std::vector<Byte> out;
    out.reserve(size);
    for (std::size_t i = 0; i < size; ++i) {
        out.push_back(static_cast<Byte>(encoded[i]));
    }
    WebPFree(encoded);
    return out;
}

// A webp carrying the fixture EXIF block: the RIFF container is rebuilt with
// the TIFF payload spliced in as a trailing EXIF chunk, the place metadata
// occupies in files phones save.
[[maybe_unused]] std::vector<Byte> exif_webp(const std::vector<Byte>& base, const std::string& make,
                                             const std::string& model, const std::string& taken,
                                             int orientation) {
    const auto tiff = exif_tiff(make, model, taken, false, false, orientation).data;
    std::vector<Byte> payload;
    for (const char c : std::string{"Exif\0\0", 6}) {
        payload.push_back(b(static_cast<unsigned char>(c)));
    }
    payload.insert(payload.end(), tiff.begin(), tiff.end());

    std::vector<Byte> out;
    const auto put32 = [&out](std::uint32_t v) {
        for (int shift = 0; shift <= 24; shift += 8) {
            out.push_back(b(static_cast<unsigned char>((v >> shift) & 0xFF)));
        }
    };
    const std::size_t chunk_len = payload.size() + (payload.size() % 2);
    out.insert(out.end(), base.begin(), base.begin() + 4); // "RIFF"
    put32(static_cast<std::uint32_t>(base.size() - 8 + chunk_len));
    out.insert(out.end(), base.begin() + 8, base.end()); // "WEBP" + image chunks
    for (const char c : std::string{"EXIF"}) {
        out.push_back(b(static_cast<unsigned char>(c)));
    }
    put32(static_cast<std::uint32_t>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());
    if (payload.size() % 2 == 1) {
        out.push_back(b(0)); // chunk payloads pad to even
    }
    return out;
}
// The historical 64x64 case, kept for the thumbnail tests.
[[maybe_unused]] std::vector<Byte> tiny_jpeg() {
    return rect_jpeg(64, 64);
}

// Same gradient as rect_jpeg, lossy-encoded via libwebp (the real VP8 path
// third-party exports carry; stb cannot decode it, so only the server's webp
// branch can read these back).
[[maybe_unused]] std::vector<Byte> rect_webp(int width, int height) {
    std::vector<unsigned char> pixels(static_cast<std::size_t>(width) *
                                      static_cast<std::size_t>(height) * 4);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const std::size_t i = (static_cast<std::size_t>(y) * static_cast<std::size_t>(width) +
                                   static_cast<std::size_t>(x)) *
                                  4U;
            pixels[i] = static_cast<unsigned char>(x * 4);
            pixels[i + 1] = static_cast<unsigned char>(y * 4);
            pixels[i + 2] = 0xE3;
            pixels[i + 3] = 0xFF;
        }
    }
    uint8_t* encoded = nullptr;
    const std::size_t size = WebPEncodeRGBA(pixels.data(), width, height, width * 4, 80, &encoded);
    if (encoded == nullptr || size == 0) {
        return {};
    }
    std::vector<Byte> out;
    out.reserve(size);
    for (std::size_t i = 0; i < size; ++i) {
        out.push_back(static_cast<Byte>(encoded[i]));
    }
    WebPFree(encoded);
    return out;
}

// A real-pixel rect_jpeg carrying the full EXIF block: capture metadata that
// must survive a server-side photo transform.
[[maybe_unused]] std::vector<Byte> exif_photo_jpeg(int width, int height, const std::string& make,
                                                   const std::string& model,
                                                   const std::string& taken, bool south, bool west,
                                                   int orientation = 1) {
    auto body = rect_jpeg(width, height);
    std::vector<Byte> out(body.begin(), body.begin() + 2); // SOI
    append_exif_segment(out, exif_tiff(make, model, taken, south, west, orientation).data);
    out.insert(out.end(), body.begin() + 2, body.end());
    return out;
}

// A real rect_jpeg with a minimal EXIF orientation spliced in after SOI: the
// decoder sees the tag, and the pixels stay traceable for geometric tests.
[[maybe_unused]] std::vector<Byte> oriented_jpeg(int width, int height, int orientation) {
    blob tiff;
    tiff.data.push_back(b('I'));
    tiff.data.push_back(b('I'));
    tiff.u16(42);
    tiff.u32(8);
    tiff.u16(1);
    tiff.tag(0x0112, 3, 1, static_cast<std::uint32_t>(orientation));
    tiff.u32(0);

    auto body = rect_jpeg(width, height);
    std::vector<Byte> out;
    out.push_back(b(0xFF));
    out.push_back(b(0xD8));
    out.push_back(b(0xFF));
    out.push_back(b(0xE1));
    const auto seg_len = static_cast<std::uint16_t>(tiff.data.size() + 8);
    out.push_back(b(static_cast<unsigned char>(seg_len >> 8)));
    out.push_back(b(static_cast<unsigned char>(seg_len & 0xFF)));
    for (const char c : std::string{"Exif\0\0", 6}) {
        out.push_back(b(static_cast<unsigned char>(c)));
    }
    out.insert(out.end(), tiff.data.begin(), tiff.data.end());
    // body already starts with SOI — splice in after ours
    out.insert(out.end(), body.begin() + 2, body.end());
    return out;
}

// Semi-transparent 32x16 PNG: two fully-opaque squares at the ends, a
// translucent band in the middle, so alpha preservation is checkable.
[[maybe_unused]] std::vector<Byte> tiny_png() {
    std::vector<unsigned char> pixels(32 * 16 * 4);
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 32; ++x) {
            const std::size_t i =
                (static_cast<std::size_t>(y) * 32U + static_cast<std::size_t>(x)) * 4U;
            pixels[i] = static_cast<unsigned char>(x * 8);
            pixels[i + 1] = static_cast<unsigned char>(y * 16);
            pixels[i + 2] = 0x40;
            pixels[i + 3] = x < 8 || x >= 24 ? 255 : 128;
        }
    }
    const auto sink = [](void* context, void* data, int size) {
        auto* target = static_cast<std::vector<Byte>*>(context);
        const auto* bytes = static_cast<const Byte*>(data);
        target->insert(target->end(), bytes, bytes + static_cast<std::size_t>(size));
    };
    std::vector<Byte> out;
    stbi_write_png_to_func(sink, &out, 32, 16, 4, pixels.data(), 0);
    return out;
}

} // namespace

} // namespace image_fixture
