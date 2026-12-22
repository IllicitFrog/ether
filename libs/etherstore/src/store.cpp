#include "ether/store/store.hpp"

#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <set>
#include <stdexcept>
#include <string>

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

} // namespace

store::store(storage_params params, db::pool& database)
    : params_(params), database_(database), objects_(params_.root) {}

net::awaitable<void> store::open() {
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

net::awaitable<void> store::ingest_chunk(const std::string& hex_hash,
                                         std::span<const std::byte> compressed) {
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
    co_await database_.query(
        "UPDATE chunks c SET refcount = sub.refs FROM ("
        "  SELECT ch.hash AS hash,"
        "         (SELECT count(*) FROM chunk_refs r WHERE r.chunk_id = ch.hash)"
        "       + (SELECT count(*) FROM recipe_images i WHERE i.chunk_hash = ch.hash) AS refs"
        "  FROM chunks ch) sub"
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

} // namespace ether::store
