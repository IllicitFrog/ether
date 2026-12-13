#include "ether/image/image.hpp"

#include <algorithm>
#include <array>
#include <cstring>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#include <stb_image.h>
#include <stb_image_resize.h>
#include <stb_image_write.h>
#pragma GCC diagnostic pop

namespace ether::image {

namespace {

const auto* u8(std::span<const std::byte> bytes) {
    return reinterpret_cast<const unsigned char*>(bytes.data());
}

std::uint16_t be16(const unsigned char* p) {
    return static_cast<std::uint16_t>((p[0] << 8) | p[1]);
}

std::uint32_t be32(const unsigned char* p) {
    return (static_cast<std::uint32_t>(p[0]) << 24) | (static_cast<std::uint32_t>(p[1]) << 16) |
           (static_cast<std::uint32_t>(p[2]) << 8) | static_cast<std::uint32_t>(p[3]);
}

// Minimal TIFF/EXIF reader: enough for DateTimeOriginal, GPS lat/lon,
// Make/Model and the Exif dimension tags.
struct tiff_reader {
    const unsigned char* base;
    std::size_t size;
    bool little{false};

    [[nodiscard]] std::uint32_t u32_at(std::size_t off) const {
        if (off + 4 > size) {
            return 0;
        }
        const unsigned char* p = base + off;
        return little ? static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
                            (static_cast<std::uint32_t>(p[2]) << 16) |
                            (static_cast<std::uint32_t>(p[3]) << 24)
                      : be32(p);
    }

    [[nodiscard]] std::uint16_t u16_at(std::size_t off) const {
        if (off + 2 > size) {
            return 0;
        }
        const unsigned char* p = base + off;
        return little ? static_cast<std::uint16_t>(p[0] | (p[1] << 8)) : be16(p);
    }

    [[nodiscard]] double rational(std::size_t off) const {
        const std::uint32_t num = u32_at(off);
        const std::uint32_t den = u32_at(off + 4);
        return den == 0 ? 0.0 : static_cast<double>(num) / static_cast<double>(den);
    }

    [[nodiscard]] std::string ascii(std::size_t off, std::uint32_t count) const {
        if (off >= size || count == 0) {
            return {};
        }
        count = std::min<std::uint32_t>(count, static_cast<std::uint32_t>(size - off));
        std::string out{reinterpret_cast<const char*>(base + off), count};
        while (!out.empty() && (out.back() == '\0' || out.back() == ' ')) {
            out.pop_back();
        }
        return out;
    }
};

struct ifd_entry {
    std::uint16_t tag;
    std::uint16_t type;
    std::uint32_t count;
    std::size_t value_off; // absolute offset of the value data
};

std::vector<ifd_entry> read_ifd(const tiff_reader& tiff, std::size_t ifd_off) {
    std::vector<ifd_entry> out;
    if (ifd_off + 2 > tiff.size) {
        return out;
    }
    const std::uint16_t entries = tiff.u16_at(ifd_off);
    std::size_t cursor = ifd_off + 2;
    for (std::uint16_t i = 0; i < entries && cursor + 12 <= tiff.size; ++i, cursor += 12) {
        ifd_entry entry;
        entry.tag = tiff.u16_at(cursor);
        entry.type = tiff.u16_at(cursor + 2);
        entry.count = tiff.u32_at(cursor + 4);
        // EXIF field types 1..12: BYTE, ASCII, SHORT, LONG, RATIONAL, ...
        static constexpr std::size_t kTypeSizes[] = {1, 1, 1, 2, 4, 8, 1, 1, 2, 4, 8, 4};
        const std::size_t type_size = entry.type < 12 ? kTypeSizes[entry.type] : 1;
        const std::size_t byte_len = type_size * entry.count;
        entry.value_off = byte_len <= 4 ? cursor + 8 : tiff.u32_at(cursor + 8);
        out.push_back(entry);
    }
    return out;
}

const ifd_entry* find(const std::vector<ifd_entry>& entries, std::uint16_t tag) {
    for (const auto& entry : entries) {
        if (entry.tag == tag) {
            return &entry;
        }
    }
    return nullptr;
}

} // namespace

bool image_extension(std::string_view name) {
    const auto dot = name.rfind('.');
    if (dot == std::string_view::npos) {
        return false;
    }
    const std::string_view ext = name.substr(dot + 1);
    return ext == "jpg" || ext == "jpeg" || ext == "JPG" || ext == "JPEG" || ext == "png" ||
           ext == "PNG" || ext == "webp" || ext == "WEBP" || ext == "gif" || ext == "GIF" ||
           ext == "bmp" || ext == "BMP";
}

std::optional<photo_meta> extract_meta(std::span<const std::byte> bytes) {
    photo_meta meta;
    int w = 0;
    int h = 0;
    int comp = 0;
    if (stbi_info_from_memory(u8(bytes), static_cast<int>(bytes.size()), &w, &h, &comp) != 0) {
        meta.width = w;
        meta.height = h;
    } else if (bytes.size() < 4 || bytes[0] != std::byte{0xFF} || bytes[1] != std::byte{0xD8}) {
        return std::nullopt; // not JPEG and not decodable header info
    }

    // JPEG segment walk to the first APP1/Exif block.
    std::size_t cursor = 2;
    std::optional<tiff_reader> exif;
    while (cursor + 4 <= bytes.size()) {
        const unsigned char* p = u8(bytes) + cursor;
        if (p[0] != 0xFF) {
            break;
        }
        const unsigned char marker = p[1];
        if (marker == 0xD8 || (marker >= 0xD0 && marker <= 0xD7) || marker == 0x01) {
            cursor += 2;
            continue;
        }
        if (marker == 0xDA || marker == 0xD9) {
            break; // start of scan: no APP1 ahead of it
        }
        const std::size_t seg_len = be16(p + 2);
        const bool is_exif = marker == 0xE1 && cursor + 4 + 6 <= bytes.size() &&
                             std::memcmp(p + 4, "Exif\0\0", 6) == 0;
        if (is_exif) {
            const std::size_t tiff_off = cursor + 4 + 6;
            if (tiff_off + 8 <= bytes.size()) {
                const unsigned char* t = u8(bytes) + tiff_off;
                const bool little = t[0] == 'I' && t[1] == 'I';
                if (little || (t[0] == 'M' && t[1] == 'M')) {
                    exif = tiff_reader{u8(bytes) + tiff_off, bytes.size() - tiff_off, little};
                    // offsets inside the TIFF block are relative to it
                    exif->base = u8(bytes) + tiff_off;
                    exif->size = bytes.size() - tiff_off;
                    break;
                }
            }
        }
        cursor += 2 + seg_len;
    }

    if (exif.has_value()) {
        const std::size_t ifd0 = exif->u32_at(4);
        const auto root = read_ifd(*exif, ifd0);
        if (const ifd_entry* make = find(root, 0x010F); make != nullptr) {
            meta.make = exif->ascii(make->value_off, make->count);
        }
        if (const ifd_entry* model = find(root, 0x0110); model != nullptr) {
            meta.model = exif->ascii(model->value_off, model->count);
        }
        std::size_t exif_ifd = 0;
        if (const ifd_entry* ptr = find(root, 0x8769); ptr != nullptr) {
            exif_ifd = exif->u32_at(ptr->value_off); // the value IS the offset
        }
        if (exif_ifd != 0) {
            const auto sub = read_ifd(*exif, exif_ifd);
            if (const ifd_entry* taken = find(sub, 0x9003); taken != nullptr) {
                meta.taken_at = exif->ascii(taken->value_off, taken->count);
            } else if (const ifd_entry* dt = find(sub, 0x0132); dt != nullptr) {
                meta.taken_at = exif->ascii(dt->value_off, dt->count);
            }
            if (const ifd_entry* w_tag = find(sub, 0xA002); w_tag != nullptr) {
                meta.width = static_cast<int>(exif->u32_at(w_tag->value_off));
            }
            if (const ifd_entry* h_tag = find(sub, 0xA003); h_tag != nullptr) {
                meta.height = static_cast<int>(exif->u32_at(h_tag->value_off));
            }
        }
        if (const ifd_entry* gps_ptr = find(root, 0x8825); gps_ptr != nullptr) {
            const auto gps = read_ifd(*exif, exif->u32_at(gps_ptr->value_off));
            const ifd_entry* lat_ref = find(gps, 1);
            const ifd_entry* lat_val = find(gps, 2);
            const ifd_entry* lon_ref = find(gps, 3);
            const ifd_entry* lon_val = find(gps, 4);
            if (lat_val != nullptr && lat_val->count == 3 && lon_val != nullptr &&
                lon_val->count == 3) {
                double lat = exif->rational(lat_val->value_off) +
                             exif->rational(lat_val->value_off + 8) / 60.0 +
                             exif->rational(lat_val->value_off + 16) / 3600.0;
                double lon = exif->rational(lon_val->value_off) +
                             exif->rational(lon_val->value_off + 8) / 60.0 +
                             exif->rational(lon_val->value_off + 16) / 3600.0;
                if (lat_ref != nullptr && exif->ascii(lat_ref->value_off, 2) == "S") {
                    lat = -lat;
                }
                if (lon_ref != nullptr && exif->ascii(lon_ref->value_off, 2) == "W") {
                    lon = -lon;
                }
                meta.lat = lat;
                meta.lon = lon;
            }
        }
    }

    if (meta.width == 0 || meta.height == 0) {
        return meta; // decoded header at least; may lack EXIF details
    }
    return meta;
}

std::optional<std::vector<std::byte>> make_thumbnail(std::span<const std::byte> bytes, int target) {
    int w = 0;
    int h = 0;
    int comp = 0;
    // Read the header first and refuse absurd dimensions BEFORE decoding:
    // stbi_load allocates w*h*channels up front, and a kilobyte PNG can
    // declare 65536x65536 (~12 GiB).
    if (stbi_info_from_memory(u8(bytes), static_cast<int>(bytes.size()), &w, &h, &comp) == 0) {
        return std::nullopt;
    }
    constexpr std::int64_t kMaxPixels = 80'000'000; // ~80 MP decode ceiling
    if (w <= 0 || h <= 0 || static_cast<std::int64_t>(w) * h > kMaxPixels) {
        return std::nullopt;
    }
    stbi_uc* pixels =
        stbi_load_from_memory(u8(bytes), static_cast<int>(bytes.size()), &w, &h, &comp, 3);
    if (pixels == nullptr) {
        return std::nullopt;
    }
    const double scale = std::min(1.0, static_cast<double>(target) / std::max(w, h));
    const int tw = std::max(1, static_cast<int>(w * scale));
    const int th = std::max(1, static_cast<int>(h * scale));
    std::vector<unsigned char> resized(static_cast<std::size_t>(tw) * static_cast<std::size_t>(th) *
                                       3);
    if (stbir_resize_uint8(pixels, w, h, 0, resized.data(), tw, th, 0, 3) == 0) {
        stbi_image_free(pixels);
        return std::nullopt;
    }
    stbi_image_free(pixels);

    std::vector<std::byte> out;
    const auto sink = [](void* context, void* data, int size) {
        auto* dest = static_cast<std::vector<std::byte>*>(context);
        const auto* chunk = static_cast<const std::byte*>(data);
        dest->insert(dest->end(), chunk, chunk + static_cast<std::size_t>(size));
    };
    if (stbi_write_jpg_to_func(sink, &out, tw, th, 3, resized.data(), 85) == 0) {
        return std::nullopt;
    }
    return out;
}

} // namespace ether::image
