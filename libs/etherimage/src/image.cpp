#include "ether/image/image.hpp"

#include <algorithm>
#include <cstring>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#include <stb_image.h>
#include <stb_image_resize.h>
#include <stb_image_write.h>
#include <webp/decode.h>
#include <webp/encode.h>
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

// Walks the JPEG segment list to the first APP1/Exif block and hands back a
// TIFF reader over it.
std::optional<tiff_reader> find_exif(std::span<const std::byte> bytes) {
    std::size_t cursor = 2;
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
                    // offsets inside the TIFF block are relative to it
                    return tiff_reader{u8(bytes) + tiff_off, bytes.size() - tiff_off, little};
                }
            }
        }
        cursor += 2 + seg_len;
    }
    return std::nullopt;
}

// One geometric pass over pixels: identity, flips, quarter turns or diagonal
// mirrors (the EXIF orientation family). Always returns a fresh buffer.
enum class geo { identity, flip_h, flip_v, rot180, rot90_cw, rot90_ccw, transpose, transverse };

geo orientation_geo(int orientation) {
    switch (orientation) {
    case 2:
        return geo::flip_h;
    case 3:
        return geo::rot180;
    case 4:
        return geo::flip_v;
    case 5:
        return geo::transpose;
    case 6:
        return geo::rot90_cw;
    case 7:
        return geo::transverse;
    case 8:
        return geo::rot90_ccw;
    default:
        return geo::identity;
    }
}

struct remapped {
    std::vector<unsigned char> pixels;
    int width{0};
    int height{0};
};

remapped rearrange(const unsigned char* src, int w, int h, int comp, geo g) {
    const bool swap =
        g == geo::rot90_cw || g == geo::rot90_ccw || g == geo::transpose || g == geo::transverse;
    remapped out;
    out.width = swap ? h : w;
    out.height = swap ? w : h;
    out.pixels.resize(static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height) *
                      static_cast<std::size_t>(comp));
    for (int dy = 0; dy < out.height; ++dy) {
        for (int dx = 0; dx < out.width; ++dx) {
            int sx = dx;
            int sy = dy;
            switch (g) {
            case geo::identity:
                break;
            case geo::flip_h:
                sx = w - 1 - dx;
                break;
            case geo::flip_v:
                sy = h - 1 - dy;
                break;
            case geo::rot180:
                sx = w - 1 - dx;
                sy = h - 1 - dy;
                break;
            case geo::rot90_cw:
                sx = dy;
                sy = h - 1 - dx;
                break;
            case geo::rot90_ccw:
                sx = w - 1 - dy;
                sy = dx;
                break;
            case geo::transpose:
                sx = dy;
                sy = dx;
                break;
            case geo::transverse:
                sx = w - 1 - dy;
                sy = h - 1 - dx;
                break;
            }
            const unsigned char* s =
                src + (static_cast<std::size_t>(sy) * static_cast<std::size_t>(w) +
                       static_cast<std::size_t>(sx)) *
                          static_cast<std::size_t>(comp);
            unsigned char* d = out.pixels.data() +
                               (static_cast<std::size_t>(dy) * static_cast<std::size_t>(out.width) +
                                static_cast<std::size_t>(dx)) *
                                   static_cast<std::size_t>(comp);
            std::memcpy(d, s, static_cast<std::size_t>(comp));
        }
    }
    return out;
}

// Box-resizes to fit `target` on the long edge and encodes as JPEG q85.
std::optional<std::vector<std::byte>> box_encode(const unsigned char* pixels, int w, int h,
                                                 int comp, int target) {
    const double scale = std::min(1.0, static_cast<double>(target) / std::max(w, h));
    const int tw = std::max(1, static_cast<int>(w * scale));
    const int th = std::max(1, static_cast<int>(h * scale));
    std::vector<unsigned char> resized(static_cast<std::size_t>(tw) * static_cast<std::size_t>(th) *
                                       static_cast<std::size_t>(comp));
    if (stbir_resize_uint8(pixels, w, h, 0, resized.data(), tw, th, 0, comp) == 0) {
        return std::nullopt;
    }
    std::vector<std::byte> out;
    const auto sink = [](void* context, void* data, int size) {
        auto* dest = static_cast<std::vector<std::byte>*>(context);
        const auto* chunk = static_cast<const std::byte*>(data);
        dest->insert(dest->end(), chunk, chunk + static_cast<std::size_t>(size));
    };
    if (stbi_write_jpg_to_func(sink, &out, tw, th, comp, resized.data(), 85) == 0) {
        return std::nullopt;
    }
    return out;
}

// stb has no WebP decoder; imports (Recipya) and galleries arrive as WebP.
bool is_webp(std::span<const std::byte> bytes) {
    return bytes.size() >= 12 && std::memcmp(bytes.data(), "RIFF", 4) == 0 &&
           std::memcmp(bytes.data() + 8, "WEBP", 4) == 0;
}

// Payload of the first RIFF chunk with this fourcc (empty when absent).
// Chunk sizes come from the file, so the walk is bounds-checked throughout.
std::span<const std::byte> webp_chunk(std::span<const std::byte> bytes, const char* fourcc) {
    std::size_t cursor = 12; // RIFF header
    while (cursor + 8 <= bytes.size()) {
        const std::size_t size = static_cast<std::size_t>(u8(bytes)[cursor + 4]) |
                                 (static_cast<std::size_t>(u8(bytes)[cursor + 5]) << 8) |
                                 (static_cast<std::size_t>(u8(bytes)[cursor + 6]) << 16) |
                                 (static_cast<std::size_t>(u8(bytes)[cursor + 7]) << 24);
        if (std::memcmp(bytes.data() + cursor, fourcc, 4) == 0) {
            const std::size_t available = bytes.size() - cursor - 8;
            return bytes.subspan(cursor + 8, std::min(size, available));
        }
        cursor += 8 + size + (size % 2); // payloads pad to even
    }
    return {};
}

// Lossless webp stores pixels as VP8L; lossy as VP8. A re-encode should
// keep the class the author chose.
bool webp_lossless(std::span<const std::byte> bytes) {
    return !webp_chunk(bytes, "VP8L").empty();
}

// The EXIF chunk carries the same "Exif\0\0" + TIFF block a JPEG APP1
// segment does; phones save orientation and capture data into webp too.
std::optional<tiff_reader> webp_exif(std::span<const std::byte> bytes) {
    const auto chunk = webp_chunk(bytes, "EXIF");
    if (chunk.size() < 8) {
        return std::nullopt;
    }
    const std::size_t tiff_off =
        chunk.size() >= 6 && std::memcmp(chunk.data(), "Exif\0\0", 6) == 0 ? 6 : 0;
    if (chunk.size() < tiff_off + 8) {
        return std::nullopt;
    }
    const unsigned char* t = u8(chunk) + tiff_off;
    const bool little = t[0] == 'I' && t[1] == 'I';
    if (!little && !(t[0] == 'M' && t[1] == 'M')) {
        return std::nullopt;
    }
    return tiff_reader{u8(chunk) + tiff_off, chunk.size() - tiff_off, little};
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
    } else if (is_webp(bytes)) {
        // stb cannot probe WebP; the header is enough for dimensions.
        if (WebPGetInfo(u8(bytes), bytes.size(), &meta.width, &meta.height) == 0) {
            return std::nullopt;
        }
    } else if (bytes.size() < 4 || bytes[0] != std::byte{0xFF} || bytes[1] != std::byte{0xD8}) {
        return std::nullopt; // not JPEG and not decodable header info
    }

    const bool jpeg_exif =
        bytes.size() >= 2 && bytes[0] == std::byte{0xFF} && bytes[1] == std::byte{0xD8};
    const auto exif = jpeg_exif ? find_exif(bytes) : webp_exif(bytes);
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
            // Dimension tags are attacker-controlled u32s: past a real sensor's
            // size they would narrow to a negative int — treat them as absent.
            constexpr std::uint32_t kMaxPlausibleDim = 1'000'000;
            if (const ifd_entry* w_tag = find(sub, 0xA002); w_tag != nullptr) {
                const std::uint32_t raw = exif->u32_at(w_tag->value_off);
                if (raw <= kMaxPlausibleDim) {
                    meta.width = static_cast<int>(raw);
                }
            }
            if (const ifd_entry* h_tag = find(sub, 0xA003); h_tag != nullptr) {
                const std::uint32_t raw = exif->u32_at(h_tag->value_off);
                if (raw <= kMaxPlausibleDim) {
                    meta.height = static_cast<int>(raw);
                }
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

    // Orientations 5–8 store the pixels sideways; report the dims a viewer
    // shows after applying the orientation.
    if (const int orientation = exif_orientation(bytes); orientation >= 5) {
        std::swap(meta.width, meta.height);
    }

    if (meta.width == 0 || meta.height == 0) {
        return meta; // decoded header at least; may lack EXIF details
    }
    return meta;
}

int exif_orientation(std::span<const std::byte> bytes) {
    const bool jpeg =
        bytes.size() >= 2 && bytes[0] == std::byte{0xFF} && bytes[1] == std::byte{0xD8};
    const auto exif = jpeg ? find_exif(bytes) : webp_exif(bytes);
    if (!exif.has_value()) {
        return 1;
    }
    const auto root = read_ifd(*exif, exif->u32_at(4));
    if (const ifd_entry* entry = find(root, 0x0112); entry != nullptr) {
        const int value = static_cast<int>(exif->u16_at(entry->value_off));
        if (value >= 1 && value <= 8) {
            return value;
        }
    }
    return 1;
}

std::optional<std::vector<std::byte>> make_thumbnail(std::span<const std::byte> bytes, int target) {
    int w = 0;
    int h = 0;
    int comp = 0;
    constexpr std::int64_t kMaxPixels = 80'000'000; // ~80 MP decode ceiling
    if (is_webp(bytes)) {
        // Header first — same decode-bomb guard as the stb path below.
        if (WebPGetInfo(u8(bytes), bytes.size(), &w, &h) == 0) {
            return std::nullopt;
        }
        if (w <= 0 || h <= 0 || static_cast<std::int64_t>(w) * h > kMaxPixels) {
            return std::nullopt;
        }
        auto* rgba = WebPDecodeRGBA(u8(bytes), bytes.size(), &w, &h);
        if (rgba == nullptr) {
            return std::nullopt;
        }
        // The JPEG re-encode drops the EXIF chunk, so bake its orientation
        // into the pixels like the stb path below does for JPEG.
        const int orientation = exif_orientation(bytes);
        std::optional<std::vector<std::byte>> thumb;
        if (orientation == 1) {
            thumb = box_encode(rgba, w, h, 4, target);
        } else {
            const remapped upright = rearrange(rgba, w, h, 4, orientation_geo(orientation));
            thumb = box_encode(upright.pixels.data(), upright.width, upright.height, 4, target);
        }
        WebPFree(rgba);
        return thumb;
    }
    // Read the header first and refuse absurd dimensions BEFORE decoding:
    // stbi_load allocates w*h*channels up front, and a kilobyte PNG can
    // declare 65536x65536 (~12 GiB).
    if (stbi_info_from_memory(u8(bytes), static_cast<int>(bytes.size()), &w, &h, &comp) == 0) {
        return std::nullopt;
    }
    if (w <= 0 || h <= 0 || static_cast<std::int64_t>(w) * h > kMaxPixels) {
        return std::nullopt;
    }
    stbi_uc* pixels =
        stbi_load_from_memory(u8(bytes), static_cast<int>(bytes.size()), &w, &h, &comp, 3);
    if (pixels == nullptr) {
        return std::nullopt;
    }
    // The re-encode below drops the EXIF block, so bake the orientation into
    // the pixels: portrait phone photos must not come out sideways. Most
    // photos carry no orientation — skip the full-image copy for them.
    const int orientation = exif_orientation(bytes);
    std::optional<std::vector<std::byte>> thumb;
    if (orientation == 1) {
        thumb = box_encode(pixels, w, h, 3, target);
    } else {
        const remapped upright = rearrange(pixels, w, h, 3, orientation_geo(orientation));
        thumb = box_encode(upright.pixels.data(), upright.width, upright.height, 3, target);
    }
    stbi_image_free(pixels);
    return thumb;
}

std::optional<edit_result> edit_image(std::span<const std::byte> bytes, int turns,
                                      const std::optional<crop_rect>& crop) {
    // GIF is refused: a re-encode would destroy its animation.
    const bool jpeg =
        bytes.size() >= 2 && bytes[0] == std::byte{0xFF} && bytes[1] == std::byte{0xD8};
    const bool png = bytes.size() >= 8 && std::memcmp(u8(bytes), "\x89PNG", 4) == 0;
    const bool webp = is_webp(bytes);
    if (!jpeg && !png && !webp) {
        return std::nullopt;
    }
    int w = 0;
    int h = 0;
    int comp = 0;
    constexpr std::int64_t kMaxPixels = 80'000'000; // ~80 MP decode ceiling
    if (webp) {
        if (WebPGetInfo(u8(bytes), bytes.size(), &w, &h) == 0) {
            return std::nullopt;
        }
    } else if (stbi_info_from_memory(u8(bytes), static_cast<int>(bytes.size()), &w, &h, &comp) ==
               0) {
        return std::nullopt;
    }
    // Header first, same decode ceiling as make_thumbnail: the decoder
    // allocates w*h*channels up front.
    if (w <= 0 || h <= 0 || static_cast<std::int64_t>(w) * h > kMaxPixels) {
        return std::nullopt;
    }
    const int channels = jpeg ? 3 : 4; // PNG and WebP keep their alpha
    unsigned char* pixels = nullptr;
    if (webp) {
        pixels = WebPDecodeRGBA(u8(bytes), bytes.size(), &w, &h);
    } else {
        pixels = stbi_load_from_memory(u8(bytes), static_cast<int>(bytes.size()), &w, &h, &comp,
                                       channels);
    }
    if (pixels == nullptr) {
        return std::nullopt;
    }
    remapped current = rearrange(pixels, w, h, channels, orientation_geo(exif_orientation(bytes)));
    if (webp) {
        WebPFree(pixels);
    } else {
        stbi_image_free(pixels);
    }
    const int quarter = ((turns % 4) + 4) % 4;
    if (quarter == 1) {
        current = rearrange(current.pixels.data(), current.width, current.height, channels,
                            geo::rot90_cw);
    } else if (quarter == 2) {
        current =
            rearrange(current.pixels.data(), current.width, current.height, channels, geo::rot180);
    } else if (quarter == 3) {
        current = rearrange(current.pixels.data(), current.width, current.height, channels,
                            geo::rot90_ccw);
    }

    // Crop in final displayed coordinates, clamped defensively to the image.
    int cx = 0;
    int cy = 0;
    int cw = current.width;
    int ch = current.height;
    if (crop.has_value()) {
        cx = std::clamp(crop->x, 0, current.width - 1);
        cy = std::clamp(crop->y, 0, current.height - 1);
        cw = std::clamp(crop->w, 1, current.width - cx);
        ch = std::clamp(crop->h, 1, current.height - cy);
    }
    std::vector<unsigned char> cropped(static_cast<std::size_t>(cw) * static_cast<std::size_t>(ch) *
                                       static_cast<std::size_t>(channels));
    for (int row = 0; row < ch; ++row) {
        const unsigned char* src =
            current.pixels.data() +
            (static_cast<std::size_t>(cy + row) * static_cast<std::size_t>(current.width) +
             static_cast<std::size_t>(cx)) *
                static_cast<std::size_t>(channels);
        std::memcpy(cropped.data() + static_cast<std::size_t>(row) * static_cast<std::size_t>(cw) *
                                         static_cast<std::size_t>(channels),
                    src, static_cast<std::size_t>(cw) * static_cast<std::size_t>(channels));
    }

    std::vector<std::byte> out;
    if (webp) {
        // Encode back as webp, keeping the author's lossless/lossy class;
        // lossy quality here mirrors the JPEG re-encode above.
        uint8_t* encoded = nullptr;
        const std::size_t out_size =
            webp_lossless(bytes) ? WebPEncodeLosslessRGBA(cropped.data(), cw, ch, cw * 4, &encoded)
                                 : WebPEncodeRGBA(cropped.data(), cw, ch, cw * 4, 85, &encoded);
        if (encoded == nullptr || out_size == 0) {
            return std::nullopt;
        }
        out.reserve(out_size);
        for (std::size_t i = 0; i < out_size; ++i) {
            out.push_back(static_cast<std::byte>(encoded[i]));
        }
        WebPFree(encoded);
        return edit_result{std::move(out), cw, ch};
    }
    const auto sink = [](void* context, void* data, int size) {
        auto* dest = static_cast<std::vector<std::byte>*>(context);
        const auto* chunk = static_cast<const std::byte*>(data);
        dest->insert(dest->end(), chunk, chunk + static_cast<std::size_t>(size));
    };
    const bool encoded =
        png ? stbi_write_png_to_func(sink, &out, cw, ch, channels, cropped.data(), 0) != 0
            : stbi_write_jpg_to_func(sink, &out, cw, ch, channels, cropped.data(), 90) != 0;
    if (!encoded) {
        return std::nullopt;
    }
    return edit_result{std::move(out), cw, ch};
}

} // namespace ether::image
