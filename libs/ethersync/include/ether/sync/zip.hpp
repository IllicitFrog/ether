#pragma once

#include <boost/asio/awaitable.hpp>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ether::sync {

// Minimal ZIP codec. The writer emits method-0 (stored) entries only —
// backups need no compression (photos and documents dominate and are already
// compressed) — but the reader also inflates method-8 (deflate) entries via
// zlib, because third-party archives (recipe imports) arrive compressed.
// Archives open in any unzipper and ether-tray can expand them with plain
// extraction.
namespace zip {

namespace net = boost::asio;

std::uint32_t crc32(std::span<const std::byte> data, std::uint32_t seed = 0);

struct entry {
    std::string name;
    std::uint64_t offset{0};          // local file header, from archive start
    std::uint64_t size{0};            // uncompressed size
    std::uint64_t compressed_size{0}; // == size for stored entries
    std::uint16_t method{0};          // 0 = stored, 8 = deflate
    std::uint32_t crc{0};
};

// Incremental writer: each add() returns the bytes to emit for that entry
// (local file header + stored data); finish() returns the central directory
// + end-of-central-directory record to append last.
class writer {
  public:
    std::vector<std::byte> add(std::string_view name, std::span<const std::byte> data);
    std::vector<std::byte> add(std::string_view name, std::string_view data);
    // Central directory + EOCD. Entries count must fit ZIP64 range checks:
    // archives are capped well below by the caller (quota).
    std::vector<std::byte> finish();

  private:
    std::vector<entry> entries_;
    std::uint64_t offset_{0};
};

// Random-access reader over a possibly-non-resident archive: `read_at`
// fetches bytes at an absolute offset (used to walk a chunk-manifest upload
// without materializing gigabytes). parse() reads only the tail and central
// directory; entry_data() fetches on demand and verifies the stored CRC.
// Both are coroutines because fetches reach the chunk store.
class reader {
  public:
    // Empty reader; only parse() produces a populated one.
    reader() = default;
    using read_at = std::function<net::awaitable<std::vector<std::byte>>(std::uint64_t offset,
                                                                         std::uint32_t length)>;

    static net::awaitable<std::expected<reader, std::string>> parse(read_at fetch,
                                                                    std::uint64_t archive_size);

    const std::vector<entry>& entries() const { return entries_; }
    // Data of one entry (fetched through read_at), CRC-checked.
    net::awaitable<std::expected<std::vector<std::byte>, std::string>>
    entry_data(const entry& e) const;

  private:
    reader(read_at fetch, std::uint64_t size) : fetch_{std::move(fetch)}, size_{size} {}
    net::awaitable<std::expected<std::vector<std::byte>, std::string>>
    read(std::uint64_t offset, std::uint32_t length) const;

    read_at fetch_;
    std::uint64_t size_{0};
    std::vector<entry> entries_;
};

// Entry-name sanitation: strips drive letters/leading slashes, resolves "..",
// and replaces separators so names can never escape the archive root.
std::string safe_name(std::string_view raw);

} // namespace zip
} // namespace ether::sync
