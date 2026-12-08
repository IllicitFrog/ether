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

// Parses JPEG APP1/EXIF (DateTimeOriginal, GPS, Make/Model) and falls back to
// the image header for dimensions. Returns nullopt for non-JPEG data.
std::optional<photo_meta> extract_meta(std::span<const std::byte> bytes);

// True when the extension looks like an image this library can handle.
bool image_extension(std::string_view name);

// Decodes, box-resizes to fit `target` on the long edge and re-encodes as
// JPEG. Returns nullopt when the bytes are not a decodable image.
std::optional<std::vector<std::byte>> make_thumbnail(std::span<const std::byte> bytes, int target);

} // namespace ether::image
