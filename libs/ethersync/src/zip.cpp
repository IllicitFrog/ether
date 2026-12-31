#include "ether/sync/zip.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <stdexcept>
#include <zlib.h>

namespace ether::sync::zip {
namespace {

constexpr std::uint32_t kLocalHeaderSig = 0x04034b50;
constexpr std::uint32_t kCentralSig = 0x02014b50;
constexpr std::uint32_t kEocdSig = 0x06054b50;
constexpr std::uint64_t kMaxEntrySize = 256ull * 1024 * 1024; // deflate-bomb guard
// A hostile EOCD can declare a central directory of ~4 GiB, which read()
// would happily allocate in one piece.
constexpr std::uint64_t kMaxCentralBytes = 64ull * 1024 * 1024;
// No ZIP64: every size/offset field the writer emits is 32-bit.
constexpr std::uint64_t kNonZip64Limit = 0xFFFF'FFFFull;

void put16(std::vector<std::byte>& out, std::uint16_t v) {
    out.push_back(static_cast<std::byte>(v & 0xFF));
    out.push_back(static_cast<std::byte>(v >> 8));
}

void put32(std::vector<std::byte>& out, std::uint32_t v) {
    out.push_back(static_cast<std::byte>(v & 0xFF));
    out.push_back(static_cast<std::byte>((v >> 8) & 0xFF));
    out.push_back(static_cast<std::byte>((v >> 16) & 0xFF));
    out.push_back(static_cast<std::byte>((v >> 24) & 0xFF));
}

std::uint16_t get16(const std::byte* p) {
    return static_cast<std::uint16_t>(std::to_integer<unsigned>(p[0]) |
                                      (std::to_integer<unsigned>(p[1]) << 8));
}

std::uint32_t get32(const std::byte* p) {
    return std::to_integer<std::uint32_t>(p[0]) | (std::to_integer<std::uint32_t>(p[1]) << 8) |
           (std::to_integer<std::uint32_t>(p[2]) << 16) |
           (std::to_integer<std::uint32_t>(p[3]) << 24);
}

std::array<std::uint32_t, 256> make_crc_table() {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t i = 0; i < 256; ++i) {
        std::uint32_t c = i;
        for (int k = 0; k < 8; ++k) {
            c = (c & 1) != 0 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        }
        table[i] = c;
    }
    return table;
}

} // namespace

std::uint32_t crc32(std::span<const std::byte> data, std::uint32_t seed) {
    static const std::array<std::uint32_t, 256> kTable = make_crc_table();
    std::uint32_t c = seed ^ 0xFFFFFFFFu;
    for (const std::byte b : data) {
        c = kTable[(c ^ std::to_integer<std::uint8_t>(b)) & 0xFF] ^ (c >> 8);
    }
    return c ^ 0xFFFFFFFFu;
}

std::string safe_name(std::string_view raw) {
    // Normalize separators, drop drive prefixes and dot segments, and reject
    // anything that could escape the archive root.
    std::string path{raw};
    for (char& c : path) {
        if (c == '\\' || c == ':' || c == '\0') {
            c = '/';
        }
    }
    std::string_view view{path};
    if (view.size() >= 2 && view[1] == '/' &&
        std::isalpha(static_cast<unsigned char>(view[0])) != 0) {
        view = view.substr(2);
    }
    std::vector<std::string_view> segments;
    std::size_t start = 0;
    while (start <= view.size()) {
        const std::size_t slash = view.find('/', start);
        const std::string_view seg = view.substr(
            start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
        if (seg == "..") {
            if (!segments.empty()) {
                segments.pop_back();
            }
        } else if (!seg.empty() && seg != ".") {
            segments.push_back(seg);
        }
        if (slash == std::string_view::npos) {
            break;
        }
        start = slash + 1;
    }
    std::string joined;
    for (std::size_t i = 0; i < segments.size(); ++i) {
        if (i != 0) {
            joined.push_back('/');
        }
        joined.append(segments[i]);
    }
    return joined.empty() ? "unnamed" : joined;
}

std::vector<std::byte> writer::add(std::string_view name, std::span<const std::byte> data) {
    const std::string clean = safe_name(name);
    // Sizes and the running offset go into 32-bit fields; past 4 GiB they
    // would silently wrap into an unreadable archive — fail loudly instead.
    if (data.size() > kNonZip64Limit ||
        offset_ + 30 + clean.size() + data.size() > kNonZip64Limit) {
        throw std::runtime_error("zip writer: entry or archive exceeds the 4 GiB non-ZIP64 limit");
    }
    const std::uint32_t crc = crc32(data);

    std::vector<std::byte> out;
    out.reserve(data.size() + 30 + clean.size());
    put32(out, kLocalHeaderSig);
    put16(out, 20);   // version needed (2.0)
    put16(out, 0);    // flags
    put16(out, 0);    // method: stored
    put16(out, 0);    // time
    put16(out, 0x21); // date (1980-01-01)
    put32(out, crc);
    put32(out, static_cast<std::uint32_t>(data.size())); // compressed
    put32(out, static_cast<std::uint32_t>(data.size())); // uncompressed
    put16(out, static_cast<std::uint16_t>(clean.size()));
    put16(out, 0); // extra length
    out.resize(out.size() + clean.size());
    std::memcpy(out.data() + 30, clean.data(), clean.size());
    out.insert(out.end(), data.begin(), data.end());

    entries_.push_back(entry{.name = clean, .offset = offset_, .size = data.size(), .crc = crc});
    offset_ += out.size();
    return out;
}

std::vector<std::byte> writer::add(std::string_view name, std::string_view data) {
    return add(name, std::span<const std::byte>{reinterpret_cast<const std::byte*>(data.data()),
                                                data.size()});
}

std::vector<std::byte> writer::finish() {
    std::vector<std::byte> out;
    for (const auto& e : entries_) {
        put32(out, kCentralSig);
        put16(out, 20);   // version made by
        put16(out, 20);   // version needed
        put16(out, 0);    // flags
        put16(out, 0);    // method: stored
        put16(out, 0);    // time
        put16(out, 0x21); // date
        put32(out, e.crc);
        put32(out, static_cast<std::uint32_t>(e.size));
        put32(out, static_cast<std::uint32_t>(e.size));
        put16(out, static_cast<std::uint16_t>(e.name.size()));
        put16(out, 0); // extra
        put16(out, 0); // comment
        put16(out, 0); // disk
        put16(out, 0); // internal attrs
        put32(out, 0); // external attrs
        put32(out, static_cast<std::uint32_t>(e.offset));
        out.insert(out.end(), reinterpret_cast<const std::byte*>(e.name.data()),
                   reinterpret_cast<const std::byte*>(e.name.data()) + e.name.size());
    }
    const std::uint64_t dir_offset = offset_;
    const std::uint64_t dir_size = out.size();
    if (dir_offset + dir_size > kNonZip64Limit || entries_.size() > 0xFFFF) {
        throw std::runtime_error("zip writer: archive exceeds the 4 GiB / 65535-entry non-ZIP64 "
                                 "limit");
    }
    put32(out, kEocdSig);
    put16(out, 0); // disk
    put16(out, 0); // cd disk
    put16(out, static_cast<std::uint16_t>(entries_.size()));
    put16(out, static_cast<std::uint16_t>(entries_.size()));
    put32(out, static_cast<std::uint32_t>(dir_size));
    put32(out, static_cast<std::uint32_t>(dir_offset));
    put16(out, 0); // comment length
    return out;
}

net::awaitable<std::expected<std::vector<std::byte>, std::string>>
reader::read(std::uint64_t offset, std::uint32_t length) const {
    if (offset + length > size_) {
        co_return std::unexpected("zip read past end of archive");
    }
    co_return co_await fetch_(offset, length);
}

net::awaitable<std::expected<reader, std::string>> reader::parse(read_at fetch,
                                                                 std::uint64_t archive_size) {
    if (archive_size < 22) {
        co_return std::unexpected("archive too small to be a zip");
    }
    reader r{std::move(fetch), archive_size};
    // EOCD lives in the last 64 KiB (comment included).
    const auto tail_len = static_cast<std::uint32_t>(std::min<std::uint64_t>(archive_size, 65536));
    auto tail = co_await r.read(archive_size - tail_len, tail_len);
    if (!tail.has_value()) {
        co_return std::unexpected(tail.error());
    }
    std::size_t eocd = std::string_view::npos;
    for (std::size_t i = tail->size() - 21; i-- > 0;) {
        if (get32(tail->data() + i) == kEocdSig) {
            eocd = i;
            break;
        }
    }
    if (eocd == std::string_view::npos) {
        co_return std::unexpected("no end-of-central-directory record");
    }
    const std::byte* rec = tail->data() + eocd;
    const std::uint16_t count = get16(rec + 10);
    const std::uint32_t cd_size = get32(rec + 12);
    const std::uint32_t cd_offset = get32(rec + 16);
    if (static_cast<std::uint64_t>(cd_offset) + cd_size > archive_size) {
        co_return std::unexpected("central directory out of bounds");
    }
    if (cd_size > kMaxCentralBytes) {
        co_return std::unexpected("central directory too large");
    }
    auto dir = co_await r.read(cd_offset, cd_size);
    if (!dir.has_value()) {
        co_return std::unexpected(dir.error());
    }
    std::size_t pos = 0;
    for (std::uint16_t i = 0; i < count; ++i) {
        if (pos + 46 > dir->size() || get32(dir->data() + pos) != kCentralSig) {
            co_return std::unexpected("corrupt central directory");
        }
        const std::byte* entry_rec = dir->data() + pos;
        const std::uint16_t method = get16(entry_rec + 10);
        if (method != 0 && method != 8) {
            co_return std::unexpected("unsupported zip compression method");
        }
        const std::uint16_t name_len = get16(entry_rec + 28);
        const std::uint16_t extra_len = get16(entry_rec + 30);
        const std::uint16_t comment_len = get16(entry_rec + 32);
        if (pos + 46 + name_len > dir->size()) {
            co_return std::unexpected("corrupt central directory entry");
        }
        entry e;
        e.name.assign(reinterpret_cast<const char*>(entry_rec + 46), name_len);
        e.compressed_size = get32(entry_rec + 20);
        e.size = get32(entry_rec + 24);
        e.method = method;
        e.crc = get32(entry_rec + 16);
        e.offset = get32(entry_rec + 42);
        if (e.size > kMaxEntrySize) {
            co_return std::unexpected("entry too large");
        }
        r.entries_.push_back(std::move(e));
        pos += 46 + static_cast<std::size_t>(name_len) + extra_len + comment_len;
    }
    co_return r;
}

net::awaitable<std::expected<std::vector<std::byte>, std::string>>
reader::entry_data(const entry& e) const {
    // Local header: 30 bytes + name + extra; the data follows. The extra
    // field length can differ from the central directory's, so read it.
    auto head = co_await read(e.offset, 30);
    if (!head.has_value() || get32(head->data()) != kLocalHeaderSig) {
        co_return std::unexpected("corrupt local header for " + e.name);
    }
    const std::uint16_t name_len = get16(head->data() + 26);
    const std::uint16_t extra_len = get16(head->data() + 28);
    if (e.compressed_size > kMaxEntrySize) {
        co_return std::unexpected("entry too large");
    }
    auto stored = co_await read(e.offset + 30 + name_len + extra_len,
                                static_cast<std::uint32_t>(e.compressed_size));
    if (!stored.has_value()) {
        co_return std::unexpected(stored.error());
    }
    if (e.method == 0) {
        if (crc32(*stored) != e.crc) {
            co_return std::unexpected("crc mismatch for " + e.name);
        }
        co_return std::move(*stored);
    }
    // Method 8: raw deflate (zip skips zlib's own header and checksum), so
    // inflate with a negative window size. The output size comes from the
    // central directory; the CRC of the result is verified below.
    std::vector<std::byte> out(static_cast<std::size_t>(e.size));
    z_stream strm{};
    strm.next_in = reinterpret_cast<Bytef*>(stored->data());
    strm.avail_in = static_cast<uInt>(stored->size());
    strm.next_out = reinterpret_cast<Bytef*>(out.data());
    strm.avail_out = static_cast<uInt>(out.size());
    if (inflateInit2(&strm, -15) != Z_OK) {
        co_return std::unexpected("inflate init failed for " + e.name);
    }
    const int rc = inflate(&strm, Z_FINISH);
    inflateEnd(&strm);
    if (rc != Z_STREAM_END || strm.total_out != e.size) {
        co_return std::unexpected("inflate failed for " + e.name);
    }
    if (crc32(out) != e.crc) {
        co_return std::unexpected("crc mismatch for " + e.name);
    }
    co_return out;
}

} // namespace ether::sync::zip
