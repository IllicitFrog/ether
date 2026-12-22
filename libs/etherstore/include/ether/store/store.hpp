#pragma once

#include <boost/asio/awaitable.hpp>
#include <boost/asio/thread_pool.hpp>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include <ether/content/chunker.hpp>
#include <ether/db/pool.hpp>
#include <ether/store/crypt.hpp>
#include <ether/store/object_store.hpp>

namespace ether::store {

namespace net = boost::asio;

struct storage_params {
    std::filesystem::path root;
    int zstd_level{3};
    bool encryption{true};
    chunking_params chunking{1024 * 1024, 2 * 1024 * 1024, 8 * 1024 * 1024};
};

struct stored_chunk {
    std::string hash_hex;
    std::uint64_t plain_size{0};
    std::uint64_t stored_size{0};
};

// Chunk-level storage: FastCDC chunking, BLAKE3 identity, zstd payload,
// optional at-rest AEAD, CAS objects and refcounted chunk rows. File and CPU
// work runs on an internal thread pool — safe to co_await from event loops.
class store {
  public:
    store(storage_params params, db::pool& database);

    // Layout dirs, sweep stale tmp files, load/create the master key.
    net::awaitable<void> open();

    struct put_result {
        std::vector<stored_chunk> chunks;
    };

    net::awaitable<put_result> put(std::span<const std::byte> data);
    // Ingest a pre-chunked, pre-compressed payload: verifies the plaintext
    // BLAKE3 while decompressing, then stores the compressed bytes as-is.
    // Throws std::runtime_error on hash mismatch.
    net::awaitable<void> ingest_chunk(const std::string& hex_hash,
                                      std::span<const std::byte> compressed);
    // Which of the hashes the store does not hold yet — one indexed query.
    net::awaitable<std::vector<std::string>>
    missing_hashes(std::span<const std::string> hex_hashes);
    // Ingests a whole batch: every chunk is hash-verified up front (one bad
    // item rejects the batch before anything is written), objects are stored,
    // and all rows land in ONE transaction — the fsync-bound server pays one
    // commit for the batch instead of one per chunk.
    net::awaitable<void>
    ingest_batch(std::vector<std::pair<std::string, std::vector<std::byte>>> chunks);
    // Browser path: hashes, compresses and stores plaintext, returning the
    // chunk hash for the client's manifest.
    net::awaitable<std::string> ingest_plain(std::span<const std::byte> plain);
    // Throws std::runtime_error on missing chunk, tamper or hash mismatch.
    net::awaitable<std::vector<std::byte>> get(const std::string& hash_hex, bool verify = true);

    net::awaitable<int> inc_ref(const std::string& hash_hex);
    net::awaitable<int> dec_ref(const std::string& hash_hex);
    // Deletes all rows with refcount <= 0 and their objects. Returns count.
    net::awaitable<std::uint64_t> gc();
    // Removes object files with no chunk row. Returns count.
    net::awaitable<std::uint64_t> sweep_orphans();

    [[nodiscard]] bool encrypted() const { return master_.has_value(); }

  private:
    std::vector<std::byte> read_chunk_blocking(const std::string& hash_hex, bool verify);
    void store_chunk(const std::vector<std::byte>& chunk, std::string& hash_hex_out,
                     std::uint64_t& plain_size_out, std::uint64_t& stored_size_out);

    storage_params params_;
    db::pool& database_;
    object_store objects_;
    std::optional<master_key> master_;
    std::optional<aead> aead_;
    net::thread_pool file_pool_;
};

} // namespace ether::store
