#pragma once

#include <boost/asio/awaitable.hpp>
#include <boost/asio/thread_pool.hpp>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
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
    // Ceiling on unreferenced chunk bytes (0 disables).
    std::uint64_t pending_cap{16ull << 30};
    // Test fixtures and benchmarks open a fresh store on a database shared with
    // other stores: they skip the checks in open(). The server never sets it.
    bool shared_database{false};
};

struct stored_chunk {
    std::string hash_hex;
    std::uint64_t plain_size{0};
    std::uint64_t stored_size{0};
};

// Thrown by open() when the store cannot be what the database says it is: a
// missing volume, a missing or wrong master key, chunk rows without objects.
struct store_mismatch : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// Chunk-level storage: FastCDC chunking, BLAKE3 identity, zstd payload,
// optional at-rest AEAD, CAS objects and refcounted chunk rows. File and CPU
// work runs on an internal thread pool — safe to co_await from event loops.
class store {
  public:
    store(storage_params params, db::pool& database);

    // Refuses a store that does not match the database (store_mismatch) before
    // creating anything; then layout dirs, stale tmp sweep, master key.
    net::awaitable<void> open();
    // Chunk rows the last open() found on disk (0 when the checks were skipped).
    [[nodiscard]] std::uint64_t verified_chunks() const noexcept { return verified_chunks_; }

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

    // ---- disaster-recovery support (admin routes; restore mode) ------------
    // Raw chunk-store envelopes and staged restore files: the DR flow moves
    // bytes verbatim, never through ingest/decrypt.
    [[nodiscard]] const std::filesystem::path& root() const noexcept { return params_.root; }
    // The blocking-file-IO pool: DR routes run subprocess waits and staged
    // reads on it instead of stalling the server's io threads.
    [[nodiscard]] net::thread_pool& file_pool() noexcept { return file_pool_; }
    // The master key bytes when the store is encrypted; nullopt otherwise.
    net::awaitable<std::optional<std::vector<std::byte>>> raw_master_key();
    // The raw stored envelope for a hash; throws when the object is missing.
    net::awaitable<std::vector<std::byte>> raw_object(const std::string& hex_hash);
    // Content-addressed object write for restore (tmp + fsync + rename;
    // existing objects are kept).
    net::awaitable<void> restore_put_object(const std::string& hex_hash,
                                            std::span<const std::byte> bytes);
    // Writes <root>/<relpath> (tmp + fsync + rename) on the file pool.
    net::awaitable<void> stage_write(const std::string& relpath, std::span<const std::byte> bytes);
    // Staged master key swap: rename master.key.restore over master.key.
    net::awaitable<void> apply_key_swap();
    struct staged_state {
        std::vector<std::pair<std::string, std::uint64_t>> pieces; // name, size
        std::uint64_t object_count{0};
        bool key_staged{false};
    };
    // `count_objects=false` skips the full shard walk — the finalize gate
    // needs the real count, but a polling status endpoint does not.
    net::awaitable<staged_state> staged_state(bool count_objects = true);
    // Concatenates staged db.dump.<seq> pieces into db.dump (BLAKE3 hex
    // returned). Called before the dump is handed to pg_restore; the staged
    // master key is swapped by apply_key_swap after the import succeeds.
    net::awaitable<std::string> restore_finalize();
    net::awaitable<void> restore_stage_clear();

    [[nodiscard]] bool encrypted() const { return master_.has_value(); }

  private:
    net::awaitable<void> require_store_for_database();
    net::awaitable<void> verify_objects();
    // Pending-ingest accounting for the unreferenced-chunk ceiling.
    net::awaitable<std::uint64_t> pending_bytes();
    net::awaitable<void> check_pending_room(std::uint64_t incoming);
    std::vector<std::byte> read_chunk_blocking(const std::string& hash_hex, bool verify);
    void store_chunk(const std::vector<std::byte>& chunk, std::string& hash_hex_out,
                     std::uint64_t& plain_size_out, std::uint64_t& stored_size_out);

    storage_params params_;
    db::pool& database_;
    object_store objects_;
    std::optional<master_key> master_;
    std::optional<aead> aead_;
    net::thread_pool file_pool_;
    // Cached pending-bytes total behind check_pending_room: a 5s-stale ceiling
    // is fine (flood guard, not accounting); gc invalidates.
    std::mutex pending_mu_;
    std::optional<std::uint64_t> pending_cache_;
    std::chrono::steady_clock::time_point pending_cached_at_{};
    std::uint64_t verified_chunks_{0};
};

} // namespace ether::store
