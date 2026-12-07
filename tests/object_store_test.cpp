#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#include <ether/content/hash.hpp>
#include <ether/store/object_store.hpp>

namespace {

namespace store = ether::store;

struct temp_root {
    std::filesystem::path path;

    temp_root() {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() / ("ether-objstore-" + std::to_string(stamp));
        std::filesystem::create_directories(path);
    }
    ~temp_root() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

const std::string kHash(64, 'a');

} // namespace

TEST_CASE("put and get round-trip through the sharded layout") {
    temp_root root;
    store::object_store objects{root.path};
    objects.ensure_layout();

    const auto payload = store::as_bytes("object payload");
    objects.put(kHash, payload);

    const auto stored = root.path / "objects" / "aa" / std::string(62, 'a');
    CHECK(std::filesystem::exists(stored));
    CHECK(objects.get(kHash) == std::vector<std::byte>{payload.begin(), payload.end()});
}

TEST_CASE("put is idempotent") {
    temp_root root;
    store::object_store objects{root.path};
    objects.ensure_layout();

    objects.put(kHash, store::as_bytes("first"));
    const auto first = objects.get(kHash);
    objects.put(kHash, store::as_bytes("ignored — object exists"));
    CHECK(objects.get(kHash) == first);
}

TEST_CASE("missing objects throw on get") {
    temp_root root;
    store::object_store objects{root.path};
    objects.ensure_layout();
    CHECK_THROWS(objects.get(kHash));
}

TEST_CASE("erase removes objects and reports") {
    temp_root root;
    store::object_store objects{root.path};
    objects.ensure_layout();
    objects.put(kHash, store::as_bytes("bye"));

    CHECK(objects.erase(kHash));
    CHECK_FALSE(objects.exists(kHash));
    CHECK_FALSE(objects.erase(kHash));
}

TEST_CASE("stale tmp files are swept") {
    temp_root root;
    store::object_store objects{root.path};
    objects.ensure_layout();

    std::ofstream stale{root.path / "tmp" / "deadbeef-partial"};
    stale << "junk";
    stale.close();

    objects.sweep_tmp();
    CHECK(std::filesystem::is_empty(root.path / "tmp"));
}

TEST_CASE("envelope encode and decode round-trip") {
    store::envelope env;
    env.encrypted = true;
    env.compressed = true;
    env.plain_size = 42;
    env.payload = std::vector<std::byte>(20, std::byte{'p'});

    const auto decoded = store::decode_envelope(store::encode_envelope(env));
    CHECK(decoded.encrypted == env.encrypted);
    CHECK(decoded.compressed == env.compressed);
    CHECK(decoded.plain_size == env.plain_size);
    CHECK(decoded.payload == env.payload);
}

TEST_CASE("malformed envelopes are rejected") {
    CHECK_THROWS(store::decode_envelope({}));
    const std::vector<std::byte> bad_magic(32, std::byte{'X'});
    CHECK_THROWS(store::decode_envelope(bad_magic));
    CHECK_THROWS(store::decode_envelope(store::encode_envelope(
        store::envelope{.encrypted = true, .payload = std::vector<std::byte>(4, std::byte{'y'})})));
}

TEST_CASE("master key is created once with mode 0600 and reloaded") {
    temp_root root;
    std::filesystem::create_directories(root.path);

    const auto first = store::load_or_create_master_key(root.path);
    const auto second = store::load_or_create_master_key(root.path);
    CHECK(first == second);

    const auto perms = std::filesystem::status(root.path / "master.key").permissions();
    CHECK((perms & std::filesystem::perms::mask) ==
          (std::filesystem::perms::owner_read | std::filesystem::perms::owner_write));
}

TEST_CASE("list objects reports stored hashes") {
    temp_root root;
    store::object_store objects{root.path};
    objects.ensure_layout();
    objects.put(kHash, store::as_bytes("x"));

    const auto listed = objects.list_objects();
    REQUIRE(listed.size() == 1);
    CHECK(listed.front() == kHash);
}
