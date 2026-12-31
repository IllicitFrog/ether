#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <random>
#include <stdexcept>
#include <string_view>
#include <vector>

#include <ether/content/compress.hpp>
#include <ether/content/hash.hpp>
#include <ether/db/migrations.hpp>
#include <ether/store/store.hpp>

namespace db = ether::db;

#include "support.hpp"

namespace {

namespace store = ether::store;

struct temp_root {
    std::filesystem::path path;

    temp_root() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() / ("ether-store-" + std::to_string(stamp));
        std::filesystem::create_directories(path);
    }
    ~temp_root() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::vector<std::byte> make_random(std::size_t size, std::uint64_t seed) {
    std::mt19937_64 rng{seed};
    std::vector<std::byte> out;
    out.reserve(size);
    for (std::size_t i = 0; i < size; ++i) {
        out.push_back(static_cast<std::byte>(rng() & 0xFF));
    }
    return out;
}

store::storage_params small_params(const std::filesystem::path& root, bool encryption) {
    store::storage_params params;
    params.root = root;
    params.zstd_level = 3;
    params.encryption = encryption;
    params.chunking = {64 * 1024, 128 * 1024, 512 * 1024};
    return params;
}

std::string object_file(const std::filesystem::path& root, const std::string& hex) {
    std::ifstream in{root / "objects" / hex.substr(0, 2) / hex.substr(2), std::ios::binary};
    return {std::istreambuf_iterator<char>{in}, {}};
}

} // namespace

TEST_CASE("put chunks, stores rows and round-trips with encryption on") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks CASCADE"));
    temp_root root;

    store::store storage{small_params(root.path, true), pool};
    ether::test::run(storage.open());

    const auto data = make_random(300 * 1024, 1);
    const auto result = ether::test::run(storage.put(data));
    REQUIRE(result.chunks.size() >= 2);

    std::vector<std::byte> rejoined;
    for (const auto& chunk : result.chunks) {
        const auto rows = ether::test::run(pool.query(
            "SELECT size, refcount, encrypted FROM chunks WHERE hash = decode($1, 'hex')",
            {chunk.hash_hex}));
        REQUIRE(rows.rows.size() == 1);
        CHECK(*rows.rows[0].cells[1] == "0");
        CHECK(*rows.rows[0].cells[2] == "t");

        const auto plain = ether::test::run(storage.get(chunk.hash_hex));
        CHECK(plain.size() == chunk.plain_size);
        rejoined.insert(rejoined.end(), plain.begin(), plain.end());
    }
    CHECK(rejoined == data);
}

TEST_CASE("objects on disk are encrypted envelopes, not plaintext") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks CASCADE"));
    temp_root root;

    store::store storage{small_params(root.path, true), pool};
    ether::test::run(storage.open());

    const auto data = make_random(200 * 1024, 2);
    const auto result = ether::test::run(storage.put(data));

    const std::string compressed_guess(reinterpret_cast<const char*>(data.data()), 64);
    for (const auto& chunk : result.chunks) {
        const std::string raw = object_file(root.path, chunk.hash_hex);
        REQUIRE(raw.size() >= 16);
        CHECK(raw.substr(0, 4) == "EOBJ");
        const auto flags = static_cast<unsigned char>(raw[5]);
        CHECK((flags & 0x01) != 0); // encrypted
        CHECK(raw.find(compressed_guess) == std::string::npos);
    }
}

TEST_CASE("tampered objects fail verification on read") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks CASCADE"));
    temp_root root;

    store::store storage{small_params(root.path, true), pool};
    ether::test::run(storage.open());

    const auto result =
        ether::test::run(storage.put(std::vector<std::byte>(100 * 1024, std::byte{'m'})));
    const auto target = root.path / "objects" / result.chunks[0].hash_hex.substr(0, 2) /
                        result.chunks[0].hash_hex.substr(2);

    std::string raw = object_file(root.path, result.chunks[0].hash_hex);
    raw[raw.size() / 2] = static_cast<char>(raw[raw.size() / 2] ^ 0x40);
    std::ofstream overwrite{target, std::ios::binary | std::ios::trunc};
    overwrite << raw;
    overwrite.close();

    CHECK_THROWS(ether::test::run(storage.get(result.chunks[0].hash_hex)));
}

TEST_CASE("duplicate puts do not duplicate chunks or touch refcounts") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks CASCADE"));
    temp_root root;

    store::store storage{small_params(root.path, true), pool};
    ether::test::run(storage.open());

    const auto data = make_random(150 * 1024, 3);
    const auto first = ether::test::run(storage.put(data));
    const auto second = ether::test::run(storage.put(data));

    REQUIRE(first.chunks.size() == second.chunks.size());
    for (std::size_t i = 0; i < first.chunks.size(); ++i) {
        CHECK(first.chunks[i].hash_hex == second.chunks[i].hash_hex);
    }
    const auto rows = ether::test::run(pool.query("SELECT count(*) FROM chunks"));
    CHECK(*rows.rows[0].cells[0] == std::to_string(first.chunks.size()));
}

TEST_CASE("reference tables drive garbage collection") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE users, chunks CASCADE"));
    temp_root root;

    store::store storage{small_params(root.path, true), pool};
    ether::test::run(storage.open());

    const auto result =
        ether::test::run(storage.put(std::vector<std::byte>(100 * 1024, std::byte{'g'})));
    const auto& hex = result.chunks[0].hash_hex;

    // A chunk_refs row (as commit() writes) is what protects a chunk; the
    // refcount column is a cache that gc() reconciles against the tables.
    ether::test::run(pool.exec(
        "INSERT INTO users (username, pass_hash) VALUES ('gcuser', 'x');"
        "INSERT INTO spaces (owner_id, name) SELECT id, 'gc' FROM users;"
        "INSERT INTO nodes (space_id, name, is_dir) SELECT id, 'f.bin', false FROM spaces;"
        "INSERT INTO versions (node_id, size) SELECT id, 1024 FROM nodes;"
        "INSERT INTO chunk_refs (version_id, chunk_id, idx, plain_offset, size) "
        "SELECT id, decode('" +
        hex + "', 'hex'), 0, 0, 1024 FROM versions"));

    CHECK(ether::test::run(storage.inc_ref(hex)) == 1);
    CHECK(ether::test::run(storage.gc()) == 0); // still referenced

    // A cascade delete drops the ref rows without telling the store; gc()
    // must reconcile and collect both the row and the stored object. Only
    // chunks past a one-day grace are collectable — freshly uploaded chunks
    // sit at refcount 0 until their commit lands, and a gc crossing a large
    // upload would 412 it — so age the row out of the grace window first.
    ether::test::run(pool.exec("DELETE FROM users"));
    CHECK(ether::test::run(storage.gc()) == 0); // inside the grace window
    ether::test::run(pool.exec("UPDATE chunks SET created_at = now() - interval '2 days'"));
    CHECK(ether::test::run(storage.gc()) >= 1);
    CHECK_FALSE(std::filesystem::exists(root.path / "objects" / hex.substr(0, 2) / hex.substr(2)));

    const auto rows = ether::test::run(
        pool.query("SELECT count(*) FROM chunks WHERE hash = decode($1, 'hex')", {hex}));
    CHECK(*rows.rows[0].cells[0] == "0");
}

TEST_CASE("open sweeps stale tmp files (crash recovery)") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks CASCADE"));
    temp_root root;

    std::filesystem::create_directories(root.path / "tmp");
    std::ofstream stale{root.path / "tmp" / "interrupted-object"};
    stale << "partial bytes from a crashed write";
    stale.close();

    store::store storage{small_params(root.path, true), pool};
    ether::test::run(storage.open());
    CHECK(std::filesystem::is_empty(root.path / "tmp"));
}

TEST_CASE("orphan object files are swept") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks CASCADE"));
    temp_root root;

    store::store storage{small_params(root.path, true), pool};
    ether::test::run(storage.open());

    const auto orphan = root.path / "objects" / "ff" / std::string(62, 'e');
    std::filesystem::create_directories(orphan.parent_path());
    std::ofstream out{orphan};
    out << "no db row points here";
    out.close();
    // sweep grace: only files older than 1 day are candidates
    std::filesystem::last_write_time(orphan, std::filesystem::file_time_type::clock::now() -
                                                 std::chrono::hours{25});

    CHECK(ether::test::run(storage.sweep_orphans()) == 1);
    CHECK_FALSE(std::filesystem::exists(orphan));
}

TEST_CASE("encryption disabled stores and reads plain envelopes") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks CASCADE"));
    temp_root root;

    store::store storage{small_params(root.path, false), pool};
    ether::test::run(storage.open());
    CHECK_FALSE(storage.encrypted());

    const auto data = make_random(100 * 1024, 4);
    const auto result = ether::test::run(storage.put(data));

    const std::string raw = object_file(root.path, result.chunks[0].hash_hex);
    CHECK((static_cast<unsigned char>(raw[5]) & 0x01) == 0); // not encrypted

    const auto plain = ether::test::run(storage.get(result.chunks[0].hash_hex));
    const std::size_t size = result.chunks[0].plain_size;
    CHECK(std::equal(plain.begin(), plain.end(), data.begin(),
                     data.begin() + static_cast<std::ptrdiff_t>(size)));
}

TEST_CASE("ingest_chunk stores verified compressed payloads") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks CASCADE"));
    temp_root root;

    store::store storage{small_params(root.path, true), pool};
    ether::test::run(storage.open());

    const auto plain = make_random(100 * 1024, 77);
    const auto compressed = store::zstd_compress(plain, 3);
    const auto hex = store::hash_hex(plain);

    ether::test::run(storage.ingest_chunk(hex, compressed));

    const auto rows = ether::test::run(
        pool.query("SELECT size::text FROM chunks WHERE hash = decode($1, 'hex')", {hex}));
    REQUIRE(rows.rows.size() == 1);
    CHECK(*rows.rows[0].cells[0] == std::to_string(plain.size()));

    const auto back = ether::test::run(storage.get(hex));
    CHECK(back == plain);

    CHECK_THROWS(ether::test::run(storage.ingest_chunk(std::string(64, '0'), compressed)));
}

TEST_CASE("ingest_chunk refuses frames declaring oversized content") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks CASCADE"));
    temp_root root;

    // small_params caps chunks at 512 KiB. A couple of kilobytes of zeros
    // compresses tiny but declares 2 MiB: the claim, not the wire size, is
    // what a decompression bomb weaponizes.
    store::store storage{small_params(root.path, true), pool};
    ether::test::run(storage.open());

    const std::vector<std::byte> plain(2 * 1024 * 1024, std::byte{0x00});
    const auto compressed = store::zstd_compress(plain, 3);
    CHECK(compressed.size() < 16 * 1024);
    CHECK_THROWS_AS(ether::test::run(storage.ingest_chunk(store::hash_hex(plain), compressed)),
                    std::runtime_error);

    // Nothing was persisted for the rejected chunk.
    const auto rows = ether::test::run(pool.query(
        "SELECT 1 FROM chunks WHERE hash = decode($1, 'hex')", {store::hash_hex(plain)}));
    CHECK(rows.rows.empty());
}

// ---- startup consistency -------------------------------------------------------
// The store and the database are one instance. Each case fills both from one
// store, damages the disk side the way a lost volume or a bad restore does,
// and reopens: the server must refuse rather than start on half an instance.

namespace {

// Writes random data through a store at root; the store is closed on return.
std::vector<std::string> seed_store(db::pool& pool, const std::filesystem::path& root,
                                    std::size_t bytes) {
    store::store storage{small_params(root, true), pool};
    ether::test::run(storage.open());
    const auto result = ether::test::run(storage.put(make_random(bytes, 7)));
    std::vector<std::string> hashes;
    for (const auto& chunk : result.chunks) {
        hashes.push_back(chunk.hash_hex);
    }
    return hashes;
}

// open() must refuse with a message containing `text`.
void expect_refusal(store::store& storage, std::string_view text) {
    try {
        ether::test::run(storage.open());
        FAIL("open accepted a store that does not match the database");
    } catch (const store::store_mismatch& err) {
        INFO("refusal: " << err.what());
        CHECK(std::string_view{err.what()}.find(text) != std::string_view::npos);
    }
}

} // namespace

TEST_CASE("open accepts the store the database was written with") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks CASCADE"));
    temp_root root;
    const auto hashes = seed_store(pool, root.path, 300 * 1024);

    store::store storage{small_params(root.path, true), pool};
    ether::test::run(storage.open());
    CHECK(storage.verified_chunks() == hashes.size());
}

TEST_CASE("open refuses a store deleted out from under the database") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks CASCADE"));
    temp_root root;
    const auto hashes = seed_store(pool, root.path, 300 * 1024);
    std::filesystem::remove_all(root.path);

    store::store storage{small_params(root.path, true), pool};
    expect_refusal(storage, "is missing but the database holds " + std::to_string(hashes.size()) +
                                " chunks");
    // Refused before creating anything: no empty objects tree, no fresh key.
    CHECK_FALSE(std::filesystem::exists(root.path));
}

TEST_CASE("open refuses to mint a key for chunks sealed with another") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks CASCADE"));
    temp_root root;
    const auto hashes = seed_store(pool, root.path, 300 * 1024);
    std::filesystem::remove(root.path / "master.key");

    store::store storage{small_params(root.path, true), pool};
    expect_refusal(storage, "master.key is missing from " + root.path.string() +
                                " but the database holds " + std::to_string(hashes.size()) +
                                " chunks sealed with it");
    // A replacement key could never read the existing chunks, so none was written.
    CHECK_FALSE(std::filesystem::exists(root.path / "master.key"));
}

TEST_CASE("open reports chunk rows whose object is gone") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks CASCADE"));
    temp_root root;
    const auto hashes = seed_store(pool, root.path, 300 * 1024);
    const std::string& victim = hashes.front();
    REQUIRE(
        std::filesystem::exists(root.path / "objects" / victim.substr(0, 2) / victim.substr(2)));
    std::filesystem::remove(root.path / "objects" / victim.substr(0, 2) / victim.substr(2));

    store::store storage{small_params(root.path, true), pool};
    expect_refusal(storage, "1 of " + std::to_string(hashes.size()) +
                                " chunk objects are missing from " + root.path.string());
}

TEST_CASE("open scans every page of chunk rows") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks CASCADE"));
    // One row past a scan page, and not one of them has an object on disk.
    ether::test::run(pool.exec(
        "INSERT INTO chunks (hash, size, stored_size, refcount, encrypted, compressed) "
        "SELECT decode(md5(g::text), 'hex') || decode(md5((g + 1)::text), 'hex'), 1, 1, 0, 'f', "
        "'f' FROM generate_series(1, 5001) g"));
    temp_root root;
    std::filesystem::create_directories(root.path / "objects");

    store::store storage{small_params(root.path, true), pool};
    expect_refusal(storage, "5001 of 5001 chunk objects are missing from ");
}

TEST_CASE("open rejects a master key that cannot read the objects") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks CASCADE"));
    temp_root root;
    const auto hashes = seed_store(pool, root.path, 300 * 1024);
    // Another instance's key: 32 bytes that sealed nothing in this store.
    {
        std::ofstream out{root.path / "master.key", std::ios::binary | std::ios::trunc};
        const auto other = make_random(32, 99);
        out.write(reinterpret_cast<const char*>(other.data()),
                  static_cast<std::streamsize>(other.size()));
    }

    store::store storage{small_params(root.path, true), pool};
    expect_refusal(storage, "master.key does not match the stored objects");
}

TEST_CASE("open refuses sealed chunks once encryption is turned off") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks CASCADE"));
    temp_root root;
    const auto hashes = seed_store(pool, root.path, 300 * 1024);

    store::store storage{small_params(root.path, false), pool};
    expect_refusal(storage, "encryption is disabled in the configuration but the database holds " +
                                std::to_string(hashes.size()) + " chunks sealed with it");
}
