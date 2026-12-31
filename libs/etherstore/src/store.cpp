#include "ether/store/store.hpp"

#include <algorithm>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <chrono>
#include <fcntl.h>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <system_error>
#include <unistd.h>

#include "ether/content/compress.hpp"
#include "ether/content/hash.hpp"

namespace ether::store {

namespace net = boost::asio;

namespace {

// A client-declared frame size is a claim, not a fact: allocating that size
// before decompressing must stay bounded by the configured chunk maximum, or
// a ~100-byte zstd frame declaring gigabytes OOMs the server before the hash
// check ever runs.
std::size_t checked_plain_size(std::uint64_t declared, std::size_t max_chunk) {
    if (declared > max_chunk) {
        throw std::runtime_error{"declared content size exceeds the chunk maximum"};
    }
    return static_cast<std::size_t>(declared);
}

std::string chunk_count(std::uint64_t n) {
    return std::to_string(n) + (n == 1 ? " chunk" : " chunks");
}

} // namespace

store::store(storage_params params, db::pool& database)
    : params_(params), database_(database), objects_(params_.root) {}

net::awaitable<void> store::open() {
    if (!params_.shared_database) {
        co_await require_store_for_database();
    }
    co_await net::co_spawn(
        file_pool_,
        [this]() -> net::awaitable<void> {
            objects_.ensure_layout();
            objects_.sweep_tmp();
            if (params_.encryption) {
                master_.emplace(load_or_create_master_key(params_.root));
                aead_.emplace(*master_);
            }
            co_return;
        },
        net::use_awaitable);
    if (!params_.shared_database) {
        co_await verify_objects();
    }
}

// The store and the database are one instance: once chunks exist, a missing
// objects tree or master key is data loss in progress. Creating them would
// hide that behind a healthy start, so refuse first and write nothing.
net::awaitable<void> store::require_store_for_database() {
    const auto counts =
        co_await database_.query("SELECT count(*), count(*) FILTER (WHERE encrypted) FROM chunks");
    const auto& cells = counts.rows.at(0).cells;
    const auto rows = std::stoull(*cells[0]);
    const auto sealed = std::stoull(*cells[1]);
    const auto root = params_.root;
    const bool encryption = params_.encryption;
    co_await net::co_spawn(
        file_pool_,
        [=]() -> net::awaitable<void> {
            std::error_code ec;
            const bool objects = std::filesystem::exists(root / "objects", ec);
            if (ec) {
                throw store_mismatch{"cannot inspect object store " + root.string() + ": " +
                                     ec.message()};
            }
            if (rows > 0 && !objects) {
                throw store_mismatch{"the objects tree " + (root / "objects").string() +
                                     " is missing but the database holds " + chunk_count(rows) +
                                     " — mount the storage volume, or restore the object store and "
                                     "master.key from backup"};
            }
            if (sealed > 0 && !encryption) {
                throw store_mismatch{"encryption is disabled in the configuration but the database "
                                     "holds " +
                                     chunk_count(sealed) + " sealed with it, which cannot be read"};
            }
            const bool key = std::filesystem::exists(root / "master.key", ec);
            if (sealed > 0 && !key) {
                throw store_mismatch{"master.key is missing from " + root.string() +
                                     " but the database holds " + chunk_count(sealed) +
                                     " sealed with it — restore it from backup; a new key cannot "
                                     "read them"};
            }
            co_return;
        },
        net::use_awaitable);
}

// Every chunk row needs its object on disk, and the key must open what it
// reads: one bad sample proves the key wrong as surely as a full read would.
net::awaitable<void> store::verify_objects() {
    constexpr std::size_t kPage = 5000;
    constexpr std::size_t kSamples = 8;
    std::optional<std::string> after; // last hash checked: keyset paging
    std::uint64_t total = 0;
    std::uint64_t missing = 0;
    std::string example; // first missing hash, for the message
    const std::string page_sql =
        "SELECT encode(hash, 'hex') FROM chunks WHERE ($1::bytea IS NULL OR hash > $1::bytea) "
        "ORDER BY hash LIMIT " +
        std::to_string(kPage);
    while (true) {
        std::vector<std::optional<std::string>> params{std::nullopt};
        if (after.has_value()) {
            params[0] = "\\x" + *after;
        }
        const auto page = co_await database_.query(page_sql, params);
        if (page.rows.empty()) {
            break;
        }
        co_await net::co_spawn(
            file_pool_,
            [&]() -> net::awaitable<void> {
                for (const auto& row : page.rows) {
                    const auto& hash = *row.cells[0];
                    ++total;
                    if (!objects_.exists(hash)) {
                        ++missing;
                        if (example.empty()) {
                            example = hash;
                        }
                    }
                    after = hash;
                }
                co_return;
            },
            net::use_awaitable);
        if (page.rows.size() < kPage) {
            break;
        }
    }
    if (missing > 0) {
        throw store_mismatch{std::to_string(missing) + " of " + std::to_string(total) +
                             " chunk objects are missing from " + params_.root.string() +
                             " (for example " + example +
                             ") — restore the object store from backup"};
    }
    if (aead_.has_value()) {
        const auto sample = co_await database_.query(
            "SELECT encode(hash, 'hex') FROM chunks WHERE encrypted ORDER BY hash LIMIT " +
            std::to_string(kSamples));
        for (const auto& row : sample.rows) {
            const auto& hash = *row.cells[0];
            co_await net::co_spawn(
                file_pool_,
                [this, &hash]() -> net::awaitable<void> {
                    try {
                        static_cast<void>(read_chunk_blocking(hash, true));
                    } catch (const std::exception& err) {
                        throw store_mismatch{"master.key does not match the stored objects (" +
                                             std::string{err.what()} + " for chunk " +
                                             hash.substr(0, 12) +
                                             ") — restore the master.key that belongs to this "
                                             "store"};
                    }
                    co_return;
                },
                net::use_awaitable);
        }
    }
    verified_chunks_ = total;
}

void store::store_chunk(const std::vector<std::byte>& chunk, std::string& hash_hex_out,
                        std::uint64_t& plain_size_out, std::uint64_t& stored_size_out) {
    const chunk_hash digest = hash_bytes(chunk);
    hash_hex_out = to_hex(digest);
    plain_size_out = chunk.size();

    std::vector<std::byte> payload = zstd_compress(chunk, params_.zstd_level);
    envelope env;
    env.compressed = true;
    env.encrypted = aead_.has_value();
    if (aead_.has_value()) {
        payload = aead_->seal(payload, std::span<const std::byte>{digest});
    }
    env.plain_size = chunk.size();
    env.payload = std::move(payload);
    const std::vector<std::byte> encoded = encode_envelope(env);
    stored_size_out = encoded.size();
    objects_.put(hash_hex_out, encoded);
}

net::awaitable<store::put_result> store::put(std::span<const std::byte> data) {
    std::vector<std::byte> input{data.begin(), data.end()};
    put_result result = co_await net::co_spawn(
        file_pool_,
        [this, input = std::move(input)]() -> net::awaitable<put_result> {
            put_result r;
            chunker cutter{params_.chunking};
            auto emit = [this, &r](const std::vector<std::byte>& piece) {
                stored_chunk sc;
                std::uint64_t plain = 0;
                std::uint64_t stored = 0;
                store_chunk(piece, sc.hash_hex, plain, stored);
                sc.plain_size = plain;
                sc.stored_size = stored;
                r.chunks.push_back(std::move(sc));
            };
            for (const auto& piece : cutter.consume(input)) {
                emit(piece);
            }
            for (const auto& piece : cutter.flush()) {
                emit(piece);
            }
            co_return r;
        },
        net::use_awaitable);

    if (!result.chunks.empty()) {
        // One multi-row insert instead of a round trip per chunk.
        std::string hashes;
        std::string sizes;
        std::string stored_sizes;
        for (const auto& chunk : result.chunks) {
            if (!hashes.empty()) {
                hashes += ',';
                sizes += ',';
                stored_sizes += ',';
            }
            hashes += chunk.hash_hex;
            sizes += std::to_string(chunk.plain_size);
            stored_sizes += std::to_string(chunk.stored_size);
        }
        co_await database_.query(
            "INSERT INTO chunks (hash, size, stored_size, refcount, encrypted, compressed) "
            "SELECT decode(h, 'hex'), s, st, 0, $1::boolean, true "
            "FROM unnest($2::text[], $3::bigint[], $4::bigint[]) AS t(h, s, st) "
            "ON CONFLICT (hash) DO NOTHING",
            {params_.encryption ? "t" : "f", "{" + hashes + "}", "{" + sizes + "}",
             "{" + stored_sizes + "}"});
    }
    co_return result;
}

// Unreferenced chunks are half-finished uploads: cap them so a flood
// cannot own the disk before the one-day gc pass.
net::awaitable<std::uint64_t> store::pending_bytes() {
    // check_pending_room runs a full aggregate per upload; a 5s-stale total
    // keeps the cap approximate but bounded — fine for a flood guard.
    {
        const std::lock_guard lock{pending_mu_};
        if (pending_cache_.has_value() &&
            std::chrono::steady_clock::now() - pending_cached_at_ < std::chrono::seconds{5}) {
            co_return *pending_cache_;
        }
    }
    const auto rows = co_await database_.query(
        "SELECT COALESCE(sum(stored_size), 0)::text FROM chunks WHERE refcount <= 0");
    const std::uint64_t total = rows.rows.empty() || !rows.rows[0].cells[0].has_value()
                                    ? 0
                                    : std::strtoull((*rows.rows[0].cells[0]).c_str(), nullptr, 10);
    {
        const std::lock_guard lock{pending_mu_};
        pending_cache_ = total;
        pending_cached_at_ = std::chrono::steady_clock::now();
    }
    co_return total;
}

net::awaitable<void> store::check_pending_room(std::uint64_t incoming) {
    if (params_.pending_cap == 0) {
        co_return; // 0 disables the ceiling
    }
    const std::uint64_t pending = co_await pending_bytes();
    if (pending + incoming > params_.pending_cap) {
        throw std::runtime_error{"pending chunk storage is full; commit or wait for the gc pass"};
    }
}

net::awaitable<void> store::ingest_chunk(const std::string& hex_hash,
                                         std::span<const std::byte> compressed) {
    co_await check_pending_room(compressed.size());
    std::vector<std::byte> body{compressed.begin(), compressed.end()};
    std::uint64_t stored_size = 0;
    std::size_t plain_size = 0;
    co_await net::co_spawn(
        file_pool_,
        [this, hex_hash, input = std::move(body), &stored_size,
         &plain_size]() mutable -> net::awaitable<void> {
            plain_size = checked_plain_size(zstd_plain_size(input), params_.chunking.max_size);
            const std::vector<std::byte> plain = zstd_decompress(input, plain_size);
            if (to_hex(hash_bytes(plain)) != hex_hash) {
                throw std::runtime_error{"chunk hash mismatch for " + hex_hash};
            }
            const chunk_hash digest = from_hex(hex_hash);
            envelope env;
            env.compressed = true;
            env.encrypted = aead_.has_value();
            if (aead_.has_value()) {
                env.payload = aead_->seal(std::move(input), std::span<const std::byte>{digest});
            } else {
                env.payload = std::move(input);
            }
            env.plain_size = plain_size;
            const std::vector<std::byte> encoded = encode_envelope(env);
            stored_size = encoded.size();
            objects_.put(hex_hash, encoded);
            co_return;
        },
        net::use_awaitable);

    co_await database_.query(
        "INSERT INTO chunks (hash, size, stored_size, refcount, encrypted, compressed) "
        "VALUES (decode($1, 'hex'), $2, $3, 0, $4, $5) ON CONFLICT (hash) DO NOTHING",
        {hex_hash, std::to_string(plain_size), std::to_string(stored_size),
         params_.encryption ? "t" : "f", "t"});
}

net::awaitable<std::vector<std::string>>
store::missing_hashes(std::span<const std::string> hex_hashes) {
    if (hex_hashes.empty()) {
        co_return std::vector<std::string>{}; // braced co_return does not deduce
    }
    // bytea literals carry a \x prefix and hex never contains a comma, so one
    // comma-joined text param maps cleanly onto a bytea[] comparison against
    // the chunks.hash unique index.
    std::string joined;
    for (const auto& hash : hex_hashes) {
        joined += "\\x";
        joined += hash;
        joined += ',';
    }
    joined.pop_back();
    const auto res = co_await database_.query("SELECT encode(hash, 'hex') FROM chunks "
                                              "WHERE hash = ANY(string_to_array($1, ',')::bytea[])",
                                              {joined});
    std::set<std::string> found;
    for (const auto& r : res.rows) {
        if (!r.cells.empty() && r.cells[0].has_value()) {
            found.insert(*r.cells[0]);
        }
    }
    std::vector<std::string> missing;
    missing.reserve(hex_hashes.size());
    for (const auto& hash : hex_hashes) {
        if (found.count(hash) == 0) {
            missing.push_back(hash);
        }
    }
    co_return missing;
}

net::awaitable<void>
store::ingest_batch(std::vector<std::pair<std::string, std::vector<std::byte>>> chunks) {
    const std::size_t count = chunks.size();
    std::uint64_t incoming = 0;
    for (const auto& [hex, compressed] : chunks) {
        incoming += compressed.size();
    }
    co_await check_pending_room(incoming);
    std::vector<std::uint64_t> plain_sizes(count);
    std::vector<std::uint64_t> stored_sizes(count, 0);
    co_await net::co_spawn(
        file_pool_,
        [this, &chunks, &plain_sizes, &stored_sizes]() -> net::awaitable<void> {
            // Verify every chunk before anything is written: one bad item
            // rejects the whole batch instead of half-committing it.
            for (std::size_t i = 0; i < chunks.size(); ++i) {
                auto& [hex, compressed] = chunks[i];
                const std::uint64_t plain_size =
                    checked_plain_size(zstd_plain_size(compressed), params_.chunking.max_size);
                const std::vector<std::byte> plain = zstd_decompress(compressed, plain_size);
                if (to_hex(hash_bytes(plain)) != hex) {
                    throw std::runtime_error{"chunk hash mismatch for " + hex};
                }
                envelope env;
                env.compressed = true;
                env.encrypted = aead_.has_value();
                if (aead_.has_value()) {
                    env.payload = aead_->seal(std::move(compressed),
                                              std::span<const std::byte>{from_hex(hex)});
                } else {
                    env.payload = std::move(compressed);
                }
                env.plain_size = plain_size;
                const std::vector<std::byte> encoded = encode_envelope(env);
                stored_sizes[i] = encoded.size();
                plain_sizes[i] = plain_size;
                objects_.put(hex, encoded);
            }
            co_return;
        },
        net::use_awaitable);

    co_await database_.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        for (std::size_t i = 0; i < count; ++i) {
            co_await tx.query(
                "INSERT INTO chunks (hash, size, stored_size, refcount, encrypted, compressed) "
                "VALUES (decode($1, 'hex'), $2, $3, 0, $4, 't') ON CONFLICT (hash) DO NOTHING",
                {chunks[i].first, std::to_string(plain_sizes[i]), std::to_string(stored_sizes[i]),
                 params_.encryption ? "t" : "f"});
        }
    });
}

net::awaitable<std::string> store::ingest_plain(std::span<const std::byte> plain) {
    co_await check_pending_room(plain.size());
    std::vector<std::byte> input{plain.begin(), plain.end()};
    const std::string hex = to_hex(hash_bytes(input));
    std::uint64_t stored_size = 0;
    co_await net::co_spawn(
        file_pool_,
        [this, &hex, &stored_size, input = std::move(input)]() -> net::awaitable<void> {
            const chunk_hash digest = from_hex(hex);
            std::vector<std::byte> payload = zstd_compress(input, params_.zstd_level);
            envelope env;
            env.compressed = true;
            env.encrypted = aead_.has_value();
            if (aead_.has_value()) {
                payload = aead_->seal(payload, std::span<const std::byte>{digest});
            }
            env.plain_size = input.size();
            env.payload = std::move(payload);
            const std::vector<std::byte> encoded = encode_envelope(env);
            stored_size = encoded.size();
            objects_.put(hex, encoded);
            co_return;
        },
        net::use_awaitable);

    co_await database_.query(
        "INSERT INTO chunks (hash, size, stored_size, refcount, encrypted, compressed) "
        "VALUES (decode($1, 'hex'), $2, $3, 0, $4, 't') ON CONFLICT (hash) DO NOTHING",
        {hex, std::to_string(plain.size()), std::to_string(stored_size),
         params_.encryption ? "t" : "f"});
    co_return hex;
}

net::awaitable<std::vector<std::byte>> store::get(const std::string& hash_hex, bool verify) {
    co_return co_await net::co_spawn(
        file_pool_,
        [this, hash_hex, verify]() -> net::awaitable<std::vector<std::byte>> {
            co_return read_chunk_blocking(hash_hex, verify);
        },
        net::use_awaitable);
}

std::vector<std::byte> store::read_chunk_blocking(const std::string& hash_hex, bool verify) {
    const envelope env = decode_envelope(objects_.get(hash_hex));

    std::vector<std::byte> payload = std::move(env.payload);
    if (env.encrypted) {
        if (!aead_.has_value()) {
            throw std::runtime_error{"chunk is encrypted but no master key is loaded"};
        }
        payload = aead_->open(payload, std::span<const std::byte>{from_hex(hash_hex)});
    }

    std::vector<std::byte> plain;
    if (env.compressed) {
        plain =
            zstd_decompress(payload, checked_plain_size(env.plain_size, params_.chunking.max_size));
    } else {
        plain = std::move(payload);
    }

    if (verify && to_hex(hash_bytes(plain)) != hash_hex) {
        throw std::runtime_error{"chunk content does not match its hash: " + hash_hex};
    }
    return plain;
}

net::awaitable<int> store::inc_ref(const std::string& hash_hex) {
    const auto result = co_await database_.query(
        "UPDATE chunks SET refcount = refcount + 1 WHERE hash = decode($1, 'hex') "
        "RETURNING refcount",
        {hash_hex});
    if (result.rows.empty()) {
        throw std::runtime_error{"unknown chunk: " + hash_hex};
    }
    co_return std::stoi(*result.rows.front().cells.front());
}

net::awaitable<int> store::dec_ref(const std::string& hash_hex) {
    const auto result = co_await database_.query(
        "UPDATE chunks SET refcount = refcount - 1 WHERE hash = decode($1, 'hex') "
        "RETURNING refcount",
        {hash_hex});
    if (result.rows.empty()) {
        throw std::runtime_error{"unknown chunk: " + hash_hex};
    }
    co_return std::stoi(*result.rows.front().cells.front());
}

net::awaitable<std::uint64_t> store::gc() {
    // Reconcile counters with the reference tables first: cascade deletes
    // (spaces, nodes, users) drop chunk_refs and recipe_images rows without
    // telling the store, so refcounts drift upward and stale chunks would
    // never look collectable.
    // One aggregate scan per reference table, not a count per chunk row —
    // the correlated form seq-scanned both unindexed tables once per chunk.
    co_await database_.query(
        "WITH refs AS (SELECT chunk_id AS hash, count(*) AS n FROM chunk_refs GROUP BY chunk_id),"
        "     imgs AS (SELECT chunk_hash AS hash, count(*) AS n"
        "              FROM recipe_images GROUP BY chunk_hash)"
        " UPDATE chunks c SET refcount = sub.refs FROM ("
        "  SELECT ch.hash AS hash, COALESCE(r.n, 0) + COALESCE(i.n, 0) AS refs"
        "  FROM chunks ch"
        "  LEFT JOIN refs r ON r.hash = ch.hash"
        "  LEFT JOIN imgs i ON i.hash = ch.hash) sub"
        " WHERE c.hash = sub.hash AND c.refcount <> sub.refs");
    const auto stale = co_await database_.query(
        // Only collect chunks that have been unreferenced for a full day:
        // freshly uploaded chunks sit at refcount 0 until their commit
        // lands, and a gc crossing a large upload would 412 it.
        "DELETE FROM chunks WHERE refcount <= 0 "
        "AND created_at < now() - interval '1 day' RETURNING encode(hash, 'hex')");

    std::uint64_t removed = 0;
    for (const auto& row : stale.rows) {
        const std::string hex = *row.cells.front();
        co_await net::co_spawn(
            file_pool_,
            [this, hex]() -> net::awaitable<void> {
                objects_.erase(hex);
                co_return;
            },
            net::use_awaitable);
        ++removed;
    }
    {
        // The aggregate just shrank; drop the cache so the next upload sees it.
        const std::lock_guard lock{pending_mu_};
        pending_cache_.reset();
    }
    co_return removed;
}

net::awaitable<std::uint64_t> store::sweep_orphans() {
    const auto files = co_await net::co_spawn(
        file_pool_,
        [this]() -> net::awaitable<std::vector<std::string>> { co_return objects_.list_objects(); },
        net::use_awaitable);

    const auto rows = co_await database_.query("SELECT encode(hash, 'hex') FROM chunks");
    std::set<std::string> known;
    for (const auto& row : rows.rows) {
        known.insert(*row.cells.front());
    }

    std::uint64_t removed = 0;
    for (const auto& hex : files) {
        if (known.contains(hex)) {
            continue;
        }
        // Grace: ingest writes the object file before its chunks row lands, so a
        // row-less object may be ms from referenced — sweep only past gc's 1 day.
        std::error_code ec;
        const auto written = std::filesystem::last_write_time(objects_.object_path(hex), ec);
        if (ec ||
            written + std::chrono::hours{24} > std::filesystem::file_time_type::clock::now()) {
            continue;
        }
        co_await net::co_spawn(
            file_pool_,
            [this, hex]() -> net::awaitable<void> {
                objects_.erase(hex);
                co_return;
            },
            net::use_awaitable);
        ++removed;
    }
    co_return removed;
}

// ---- disaster-recovery support ---------------------------------------------

namespace {

void write_all(int fd, std::span<const std::byte> data) {
    while (!data.empty()) {
        const ssize_t n = ::write(fd, data.data(), data.size());
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            throw std::runtime_error{"staging write failed"};
        }
        data = data.subspan(static_cast<std::size_t>(n));
    }
}

// Staging writes mirror the object-store discipline: temp file, fsync, rename
// — a crash mid-restore never leaves a torn staging file behind.
void write_stage_file(const std::filesystem::path& dst, std::span<const std::byte> bytes) {
    std::filesystem::create_directories(dst.parent_path());
    const auto tmp = dst.parent_path() /
                     ("." + dst.filename().string() + ".tmp-" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        throw std::runtime_error{"cannot create staging file: " + tmp.string()};
    }
    try {
        write_all(fd, bytes);
        if (::fsync(fd) != 0) {
            throw std::runtime_error{"fsync failed on staging file"};
        }
    } catch (...) {
        ::close(fd);
        std::error_code ec;
        std::filesystem::remove(tmp, ec);
        throw;
    }
    ::close(fd);
    std::error_code ec;
    std::filesystem::rename(tmp, dst, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        throw std::runtime_error{"cannot move staging file into place: " + dst.string()};
    }
}

std::uint64_t count_objects_blocking(const std::filesystem::path& root) {
    std::uint64_t count = 0;
    std::error_code ec;
    for (const auto& shard : std::filesystem::directory_iterator(root / "objects", ec)) {
        if (!shard.is_directory()) {
            continue;
        }
        for (const auto& entry : std::filesystem::directory_iterator(shard.path(), ec)) {
            if (entry.is_regular_file()) {
                ++count;
            }
        }
    }
    return count;
}

} // namespace

net::awaitable<std::vector<std::byte>> store::raw_object(const std::string& hex_hash) {
    std::vector<std::byte> out;
    co_await net::co_spawn(
        file_pool_,
        [this, hex_hash, &out]() -> net::awaitable<void> {
            out = objects_.get(hex_hash);
            co_return;
        },
        net::use_awaitable);
    co_return out;
}

net::awaitable<std::optional<std::vector<std::byte>>> store::raw_master_key() {
    std::optional<std::vector<std::byte>> out;
    co_await net::co_spawn(
        file_pool_,
        [this, &out]() -> net::awaitable<void> {
            std::error_code ec;
            const auto path = params_.root / "master.key";
            if (!std::filesystem::exists(path, ec) || master_.has_value() == false) {
                co_return; // unencrypted store: nothing to mirror
            }
            std::ifstream in{path, std::ios::binary};
            if (!in) {
                throw std::runtime_error{"cannot read master.key"};
            }
            std::vector<std::byte> bytes;
            char buf[4096];
            while (in) {
                in.read(buf, sizeof(buf));
                const auto got = static_cast<std::size_t>(in.gcount());
                if (got == 0) {
                    break;
                }
                bytes.insert(bytes.end(), reinterpret_cast<std::byte*>(buf),
                             reinterpret_cast<std::byte*>(buf) + got);
            }
            out = std::move(bytes);
            co_return;
        },
        net::use_awaitable);
    co_return out;
}

net::awaitable<void> store::restore_put_object(const std::string& hex_hash,
                                               std::span<const std::byte> bytes) {
    co_await net::co_spawn(
        file_pool_,
        [this, hex_hash, bytes]() -> net::awaitable<void> {
            objects_.put(hex_hash, bytes);
            co_return;
        },
        net::use_awaitable);
}

net::awaitable<void> store::stage_write(const std::string& relpath,
                                        std::span<const std::byte> bytes) {
    co_await net::co_spawn(
        file_pool_,
        [this, relpath, bytes]() -> net::awaitable<void> {
            write_stage_file(params_.root / relpath, bytes);
            co_return;
        },
        net::use_awaitable);
}

net::awaitable<void> store::apply_key_swap() {
    co_await net::co_spawn(
        file_pool_,
        [this]() -> net::awaitable<void> {
            std::error_code ec;
            const auto staged = params_.root / "master.key.restore";
            if (!std::filesystem::exists(staged, ec)) {
                co_return; // nothing staged: keep the fresh key
            }
            std::filesystem::rename(staged, params_.root / "master.key", ec);
            if (ec) {
                throw std::runtime_error{"cannot swap staged master key"};
            }
            co_return;
        },
        net::use_awaitable);
}

net::awaitable<struct store::staged_state> store::staged_state(bool count_objects) {
    struct store::staged_state out;
    co_await net::co_spawn(
        file_pool_,
        [this, &out, count_objects]() -> net::awaitable<void> {
            std::error_code ec;
            const auto dir = params_.root / "restore";
            for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
                if (!entry.is_regular_file() ||
                    entry.path().filename().string().rfind("db.dump.", 0) != 0) {
                    continue;
                }
                out.pieces.emplace_back(entry.path().filename().string(), entry.file_size(ec));
            }
            std::sort(out.pieces.begin(), out.pieces.end());
            // Only callers that gate on completeness pay the shard walk; a
            // polling status endpoint must not walk 100k objects per call.
            out.object_count = count_objects ? count_objects_blocking(params_.root) : 0;
            out.key_staged = std::filesystem::exists(params_.root / "master.key.restore", ec);
            co_return;
        },
        net::use_awaitable);
    co_return out;
}

net::awaitable<std::string> store::restore_finalize() {
    std::string hex;
    co_await net::co_spawn(
        file_pool_,
        [this, &hex]() -> net::awaitable<void> {
            const auto dir = params_.root / "restore";
            const auto dst = dir / "db.dump";
            std::vector<std::pair<std::string, std::uint64_t>> pieces;
            std::error_code ec;
            for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
                const auto name = entry.path().filename().string();
                if (name.rfind("db.dump.", 0) == 0 && name != "db.dump") {
                    pieces.emplace_back(name, entry.file_size(ec));
                }
            }
            std::sort(pieces.begin(), pieces.end());
            if (pieces.empty()) {
                throw std::runtime_error{"no staged db dump pieces"};
            }
            hasher h;
            std::ofstream out{dst, std::ios::binary | std::ios::trunc};
            if (!out) {
                throw std::runtime_error{"cannot assemble restore dump"};
            }
            for (const auto& [name, size] : pieces) {
                std::ifstream in{dir / name, std::ios::binary};
                if (!in) {
                    throw std::runtime_error{"staged piece vanished: " + name};
                }
                std::vector<char> buf(1 << 20);
                while (in) {
                    in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
                    const auto got = static_cast<std::size_t>(in.gcount());
                    if (got == 0) {
                        break;
                    }
                    h.update(std::span<const std::byte>{
                        reinterpret_cast<const std::byte*>(buf.data()), got});
                    out.write(buf.data(), static_cast<std::streamsize>(got));
                }
            }
            out.flush();
            if (!out) {
                throw std::runtime_error{"failed assembling restore dump"};
            }
            hex = to_hex(h.finish());
            for (const auto& [name, size] : pieces) {
                std::filesystem::remove(dir / name, ec);
            }
            // The staged master key swap deliberately happens in
            // apply_key_swap, after pg_restore succeeds: finalize must leave
            // the server able to boot on its fresh key if apply never runs.
            co_return;
        },
        net::use_awaitable);
    co_return hex;
}

net::awaitable<void> store::restore_stage_clear() {
    co_await net::co_spawn(
        file_pool_,
        [this]() -> net::awaitable<void> {
            std::error_code ec;
            std::filesystem::remove_all(params_.root / "restore", ec);
            co_return;
        },
        net::use_awaitable);
}

} // namespace ether::store
