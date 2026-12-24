#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ether::image {

struct photo_meta {
    std::string taken_at; // "YYYY-MM-DD HH:MM:SS" EXIF style, empty when absent
    std::optional<double> lat;
    std::optional<double> lon;
    std::string make;
    std::string model;
    int width{0};
    int height{0};
};

// Parses JPEG APP1/EXIF and the WebP EXIF chunk (DateTimeOriginal, GPS,
// Make/Model) and falls back to the image header for dimensions (stb formats
// plus WebP). Returns nullopt for data it cannot probe at all.
std::optional<photo_meta> extract_meta(std::span<const std::byte> bytes);

// True when the extension looks like an image this library can handle.
bool image_extension(std::string_view name);

// Decodes, applies the EXIF orientation, box-resizes to fit `target` on the
// long edge and re-encodes as JPEG. Returns nullopt when the bytes are not a
// decodable image.
std::optional<std::vector<std::byte>> make_thumbnail(std::span<const std::byte> bytes, int target);

// EXIF orientation (tag 0x0112), 1–8; 1 when absent or unparseable. Reads
// JPEG APP1 segments and WebP EXIF chunks.
int exif_orientation(std::span<const std::byte> bytes);

struct crop_rect {
    int x{0};
    int y{0};
    int w{0};
    int h{0};
};

struct edit_result {
    std::vector<std::byte> bytes;
    int width{0};
    int height{0};
};

// Decodes, bakes the EXIF orientation into the pixels, rotates `turns`
// quarter-turns clockwise, then crops (`crop` coordinates are in the final
// displayed image). JPEG in re-encodes as JPEG, PNG in as PNG with alpha,
// WebP in as WebP (lossless stays lossless); anything else is nullopt. The
// caller clamps/validates the crop.
std::optional<edit_result> edit_image(std::span<const std::byte> bytes, int turns,
                                      const std::optional<crop_rect>& crop);

} // namespace ether::image
