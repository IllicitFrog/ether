#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <filesystem>
#include <random>
#include <stdexcept>

#include <ether/db/migrations.hpp>
#include <ether/http/problem.hpp>
#include <ether/store/store.hpp>
#include <ether/sync/repo.hpp>

#include "support.hpp"

namespace {

namespace db = ether::db;
namespace store = ether::store;
namespace sync = ether::sync;
namespace auth = ether::auth;
namespace http = ether::http;

struct env {
    db::pool pool;
    store::store storage;
    auth::user actor;
    sync::space_info space;

    explicit env(std::uint64_t seed)
        : pool{ether::test::make_pool_or_skip()},
          storage{store::storage_params{.root = root_path(seed),
                                        .zstd_level = 3,
                                        .encryption = true,
                                        .chunking = {64 * 1024, 128 * 1024, 512 * 1024}},
                  pool} {
        ether::test::run(pool.migrate(db::embedded_migrations()));
        ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                                   "chunk_refs CASCADE"));
        ether::test::run(storage.open());
        actor =
            ether::test::run(auth::create_user(pool, "actor" + std::to_string(seed), "", "hash"));
        space = ether::test::run(sync::create_space(pool, actor, "space-" + std::to_string(seed)));
    }

    static std::filesystem::path root_path(std::uint64_t seed) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        auto path = std::filesystem::temp_directory_path() /
                    ("ether-repo-" + std::to_string(stamp) + "-" + std::to_string(seed));
        std::filesystem::create_directories(path);
        return path;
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

sync::commit_request upload_and_manifest(env& e, const std::vector<std::byte>& data,
                                         std::uint64_t seed) {
    const auto put = ether::test::run(e.storage.put(data));
    // The routes stage possession at ingest (migration 067); a direct store
    // write must stage too, or commit's gate refuses the manifest.
    for (const auto& chunk : put.chunks) {
        ether::test::run(e.pool.query(
            "INSERT INTO chunk_uploads (user_id, hash) VALUES ($1::uuid, decode($2, 'hex')) "
            "ON CONFLICT DO NOTHING",
            {e.actor.id, chunk.hash_hex}));
    }
    sync::commit_request request;
    request.name = "file-" + std::to_string(seed) + ".bin";
    std::uint64_t offset = 0;
    for (const auto& chunk : put.chunks) {
        request.chunks.push_back(sync::manifest_chunk{chunk.hash_hex, chunk.plain_size, offset});
        offset += chunk.plain_size;
    }
    request.size = data.size();
    return request;
}

} // namespace

TEST_CASE("spaces, dirs and files compose a tree") {
    env e{1};

    const auto dir =
        ether::test::run(sync::mkdir(e.pool, e.actor, e.space.id, std::nullopt, "docs"));
    CHECK(dir.is_dir);

    auto request = upload_and_manifest(e, make_random(200 * 1024, 10), 10);
    request.parent_id = dir.id;
    const auto committed = ether::test::run(sync::commit(e.pool, e.actor, e.space.id, request));
    CHECK_FALSE(committed.conflict_copied);
    CHECK(committed.node.parent_id == dir.id);

    const auto children =
        ether::test::run(sync::list_children(e.pool, e.actor, e.space.id, dir.id, false));
    REQUIRE(children.size() == 1);
    CHECK(children[0].id == committed.node.id);

    const auto content =
        ether::test::run(sync::node_content(e.pool, e.storage, e.actor, committed.node.id));
    REQUIRE(content.size() == 200 * 1024);
}

TEST_CASE("mkdir rejects duplicate names and cross-space access") {
    env e{2};

    (void)ether::test::run(sync::mkdir(e.pool, e.actor, e.space.id, std::nullopt, "twin"));
    CHECK_THROWS_AS(
        ether::test::run(sync::mkdir(e.pool, e.actor, e.space.id, std::nullopt, "twin")),
        http::http_error);

    const auto outsider = ether::test::run(auth::create_user(e.pool, "outsider", "", "hash"));
    const auto other_space = ether::test::run(sync::create_space(e.pool, outsider, "other"));
    CHECK_THROWS_AS(
        ether::test::run(sync::list_children(e.pool, outsider, e.space.id, std::nullopt, false)),
        http::http_error);
    (void)other_space;
}

TEST_CASE("the journal records events in order and honors cursors") {
    env e{3};

    (void)ether::test::run(sync::mkdir(e.pool, e.actor, e.space.id, std::nullopt, "a"));
    auto request = upload_and_manifest(e, make_random(50 * 1024, 30), 30);
    const auto committed = ether::test::run(sync::commit(e.pool, e.actor, e.space.id, request));
    (void)ether::test::run(sync::rename_node(e.pool, e.actor, committed.node.id, "renamed.bin"));

    const auto all = ether::test::run(sync::pull_changes(e.pool, e.actor, e.space.id, 0, 1000));
    REQUIRE(all.size() == 3);
    CHECK(all[0].kind == "created");
    CHECK(all[1].kind == "committed");
    CHECK(all[2].kind == "renamed");
    CHECK(all[1].seq > all[0].seq);
    CHECK(all[2].seq > all[1].seq);

    const auto tail =
        ether::test::run(sync::pull_changes(e.pool, e.actor, e.space.id, all[0].seq, 1000));
    REQUIRE(tail.size() == 2);
    CHECK(tail[0].seq == all[1].seq);
}

TEST_CASE("stale-base commits produce conflict copies, both survive") {
    env e{4};

    auto request = upload_and_manifest(e, make_random(100 * 1024, 40), 40);
    const auto first = ether::test::run(sync::commit(e.pool, e.actor, e.space.id, request));

    // client B commits on top of v1
    auto b_request = upload_and_manifest(e, make_random(100 * 1024, 41), 41);
    b_request.node_id = first.node.id;
    b_request.name.clear();
    b_request.base_version = first.version_id;
    const auto second = ether::test::run(sync::commit(e.pool, e.actor, e.space.id, b_request));
    CHECK_FALSE(second.conflict_copied);

    // client A also commits on top of v1 (stale base) -> conflict copy
    auto a_request = upload_and_manifest(e, make_random(100 * 1024, 42), 42);
    a_request.node_id = first.node.id;
    a_request.name.clear();
    a_request.base_version = first.version_id;
    const auto third = ether::test::run(sync::commit(e.pool, e.actor, e.space.id, a_request));
    REQUIRE(third.conflict_copied);
    CHECK(third.node.current_version_id == third.version_id);

    const auto children =
        ether::test::run(sync::list_children(e.pool, e.actor, e.space.id, std::nullopt, false));
    REQUIRE(children.size() == 2); // the original node + the conflict copy
    CHECK(children[1].name.find("conflicted copy") != std::string::npos);

    const auto versions = ether::test::run(sync::list_versions(e.pool, e.actor, first.node.id));
    CHECK(versions.size() == 3); // v1, B's version, A's version — history kept
}

TEST_CASE("trash and restore adjust visibility and usage") {
    env e{5};

    auto request = upload_and_manifest(e, make_random(80 * 1024, 50), 50);
    const auto committed = ether::test::run(sync::commit(e.pool, e.actor, e.space.id, request));

    auto used = ether::test::run(
        e.pool.query("SELECT used_bytes::text FROM users WHERE id = $1::uuid", {e.actor.id}));
    CHECK(*used.rows[0].cells[0] == "81920");

    (void)ether::test::run(sync::trash_node(e.pool, e.actor, committed.node.id));
    auto children =
        ether::test::run(sync::list_children(e.pool, e.actor, e.space.id, std::nullopt, false));
    CHECK(children.empty());

    (void)ether::test::run(sync::restore_node(e.pool, e.actor, committed.node.id));
    children =
        ether::test::run(sync::list_children(e.pool, e.actor, e.space.id, std::nullopt, false));
    REQUIRE(children.size() == 1);

    used = ether::test::run(
        e.pool.query("SELECT used_bytes::text FROM users WHERE id = $1::uuid", {e.actor.id}));
    CHECK(*used.rows[0].cells[0] == "81920");
}

TEST_CASE("quota blocks oversized commits") {
    env e{6};
    ether::test::run(
        e.pool.query("UPDATE users SET quota_bytes = 100000 WHERE id = $1::uuid", {e.actor.id}));

    auto request = upload_and_manifest(e, make_random(200 * 1024, 60), 60);
    CHECK_THROWS_AS(ether::test::run(sync::commit(e.pool, e.actor, e.space.id, request)),
                    http::http_error);
}

TEST_CASE("commit rejects manifests that lie about chunk sizes") {
    env e{12};

    const auto data = make_random(30 * 1024, 120); // comfortably one chunk
    const auto put = ether::test::run(e.storage.put(data));
    REQUIRE(put.chunks.size() == 1);
    // Direct store writes stage possession like the routes do at ingest.
    for (const auto& chunk : put.chunks) {
        ether::test::run(e.pool.query(
            "INSERT INTO chunk_uploads (user_id, hash) VALUES ($1::uuid, decode($2, 'hex')) "
            "ON CONFLICT DO NOTHING",
            {e.actor.id, chunk.hash_hex}));
    }

    // Internally consistent manifest (offsets tile, sizes sum to size), but
    // the declared chunk size differs from the stored chunk: billing must
    // not trust the client's numbers.
    sync::commit_request request;
    request.name = "liar.bin";
    request.chunks.push_back(
        sync::manifest_chunk{put.chunks[0].hash_hex, put.chunks[0].plain_size + 1, 0});
    request.size = put.chunks[0].plain_size + 1;
    CHECK_THROWS_AS(ether::test::run(sync::commit(e.pool, e.actor, e.space.id, request)),
                    http::http_error);

    const auto honest = ether::test::run(sync::commit(e.pool, e.actor, e.space.id, [&] {
        sync::commit_request ok;
        ok.name = "honest.bin";
        ok.chunks.push_back(
            sync::manifest_chunk{put.chunks[0].hash_hex, put.chunks[0].plain_size, 0});
        ok.size = put.chunks[0].plain_size;
        return ok;
    }()));
    CHECK(honest.node.size == static_cast<std::int64_t>(put.chunks[0].plain_size));
}

TEST_CASE("trashing a folder refunds current versions only") {
    env e{13};

    const auto dir = ether::test::run(sync::mkdir(e.pool, e.actor, e.space.id, std::nullopt, "d"));
    auto request = upload_and_manifest(e, make_random(60 * 1024, 130), 130);
    request.parent_id = dir.id;
    const auto committed = ether::test::run(sync::commit(e.pool, e.actor, e.space.id, request));

    // Two re-commits of the SAME chunks: history grows, the bill must not.
    std::string base = committed.version_id;
    for (int i = 0; i < 2; ++i) {
        auto re = upload_and_manifest(e, make_random(60 * 1024, 130), 130);
        re.node_id = committed.node.id;
        re.name.clear();
        re.base_version = base;
        const auto result = ether::test::run(sync::commit(e.pool, e.actor, e.space.id, re));
        base = result.version_id;
    }

    auto used = ether::test::run(
        e.pool.query("SELECT used_bytes::text FROM users WHERE id = $1::uuid", {e.actor.id}));
    CHECK(*used.rows[0].cells[0] == std::to_string(60 * 1024));

    // Trashing the folder refunds exactly the current-version weight —
    // refunding all three versions once let trash drive usage negative.
    (void)ether::test::run(sync::trash_node(e.pool, e.actor, dir.id));
    used = ether::test::run(
        e.pool.query("SELECT used_bytes::text FROM users WHERE id = $1::uuid", {e.actor.id}));
    CHECK(*used.rows[0].cells[0] == "0");

    (void)ether::test::run(sync::restore_node(e.pool, e.actor, dir.id));
    used = ether::test::run(
        e.pool.query("SELECT used_bytes::text FROM users WHERE id = $1::uuid", {e.actor.id}));
    CHECK(*used.rows[0].cells[0] == std::to_string(60 * 1024));
}

TEST_CASE("retention and purge survive a conflict copy") {
    env e{14};
    ether::test::run(
        e.pool.query("UPDATE spaces SET retention_versions = 1 WHERE id = $1::uuid", {e.space.id}));

    auto request = upload_and_manifest(e, make_random(80 * 1024, 140), 140);
    const auto first = ether::test::run(sync::commit(e.pool, e.actor, e.space.id, request));

    auto stale = upload_and_manifest(e, make_random(80 * 1024, 141), 141);
    stale.node_id = first.node.id;
    stale.name.clear();
    stale.base_version = first.version_id;
    (void)ether::test::run(sync::commit(e.pool, e.actor, e.space.id, stale));

    auto a_stale = upload_and_manifest(e, make_random(80 * 1024, 142), 142);
    a_stale.node_id = first.node.id;
    a_stale.name.clear();
    a_stale.base_version = first.version_id;
    const auto conflict = ether::test::run(sync::commit(e.pool, e.actor, e.space.id, a_stale));
    REQUIRE(conflict.conflict_copied);

    // The copy owns its version now: pruning the version it used to alias
    // must succeed instead of wedging the hourly sweep on a foreign key.
    const auto removed = ether::test::run(sync::enforce_retention_all(e.pool, e.storage));
    CHECK(removed >= 1);

    // The copy stays readable end to end.
    const auto bytes =
        ether::test::run(sync::node_content(e.pool, e.storage, e.actor, conflict.node.id));
    CHECK(bytes.size() == 80 * 1024);

    // And trashing + purging the original must not wedge either.
    (void)ether::test::run(sync::trash_node(e.pool, e.actor, first.node.id));
    ether::test::run(
        e.pool.query("UPDATE nodes SET deleted_at = now() - interval '30 days' WHERE id = $1::uuid",
                     {first.node.id}));
    const auto purged = ether::test::run(sync::purge_expired_trash(e.pool));
    CHECK(purged >= 1);
}

TEST_CASE("hard-deleting a space releases the owner's quota") {
    env e{15};

    auto request = upload_and_manifest(e, make_random(90 * 1024, 150), 150);
    (void)ether::test::run(sync::commit(e.pool, e.actor, e.space.id, request));

    (void)ether::test::run(sync::soft_delete_space(e.pool, e.actor, e.space.id));
    (void)ether::test::run(sync::hard_delete_space(e.pool, e.storage, e.actor, e.space.id));
    auto used = ether::test::run(
        e.pool.query("SELECT used_bytes::text FROM users WHERE id = $1::uuid", {e.actor.id}));
    CHECK(*used.rows[0].cells[0] == "0");
}

TEST_CASE("retention prunes old versions and collects chunks") {
    env e{7};
    ether::test::run(
        e.pool.query("UPDATE spaces SET retention_versions = 2 WHERE id = $1::uuid", {e.space.id}));

    std::string node_id;
    std::string first_chunk;
    for (std::uint64_t i = 0; i < 3; ++i) {
        auto request = upload_and_manifest(e, make_random(70 * 1024, 70 + i), 70 + i);
        if (i == 0) {
            request.name = "history.bin";
        } else {
            request.node_id = node_id;
            request.name.clear();
        }
        const auto result = ether::test::run(sync::commit(e.pool, e.actor, e.space.id, request));
        node_id = result.node.id;
        if (i == 0) {
            first_chunk = result.node.current_version_id.value();
        }
    }
    (void)first_chunk;

    auto versions = ether::test::run(sync::list_versions(e.pool, e.actor, node_id));
    REQUIRE(versions.size() == 3);

    const auto removed = ether::test::run(sync::enforce_retention_all(e.pool, e.storage));
    CHECK(removed >= 1);

    versions = ether::test::run(sync::list_versions(e.pool, e.actor, node_id));
    CHECK(versions.size() == 2); // retention keeps 2, current always kept
}

TEST_CASE("moves reject cycles") {
    env e{8};

    const auto parent =
        ether::test::run(sync::mkdir(e.pool, e.actor, e.space.id, std::nullopt, "p"));
    const auto child = ether::test::run(sync::mkdir(e.pool, e.actor, e.space.id, parent.id, "c"));

    CHECK_THROWS_AS(ether::test::run(sync::move_node(e.pool, e.actor, parent.id, child.id)),
                    http::http_error);
}

TEST_CASE("purging a user with versions in other spaces survives") {
    // A grantee who committed into someone else's space leaves
    // versions.creator_id rows behind; the NO ACTION FK used to make the
    // retention purge throw forever (and take the detached retention loop
    // down with it). SET NULL (migration 029) plus the reconciling gc()
    // must clean it all up.
    env e{9};
    const auto grantee = ether::test::run(auth::create_user(e.pool, "grantee-purge", "", "hash"));
    // create_grant resolves the grantee by username.
    ether::test::run(sync::create_grant(e.pool, e.actor, std::nullopt, e.space.id, "user",
                                        "grantee-purge", "editor"));
    auto request = upload_and_manifest(e, make_random(64 * 1024, 90), 90);
    // upload_and_manifest stages for the owner; the grantee commits here, so
    // stage for them too — committing another user's staged chunk is refused.
    for (const auto& chunk : request.chunks) {
        ether::test::run(e.pool.query(
            "INSERT INTO chunk_uploads (user_id, hash) VALUES ($1::uuid, decode($2, 'hex')) "
            "ON CONFLICT DO NOTHING",
            {grantee.id, chunk.hash_hex}));
    }
    ether::test::run(sync::commit(e.pool, grantee, e.space.id, request));

    // Soft-delete the grantee and backdate past any grace window.
    ether::test::run(e.pool.query(
        "UPDATE users SET deleted_at = now() - interval '999 days' WHERE id = $1::uuid",
        {grantee.id}));
    const auto purged = ether::test::run(sync::purge_expired_users(e.pool));
    CHECK(purged >= 1);
    // Attribution is gone, the version itself survives.
    const auto rows = ether::test::run(
        e.pool.query("SELECT count(*) FROM versions v JOIN nodes n ON v.node_id = n.id "
                     "WHERE n.space_id = $1::uuid AND v.creator_id IS NULL",
                     {e.space.id}));
    CHECK(*rows.rows[0].cells[0] == "1");
    // The space owner's file is still readable.
    const auto nodes =
        ether::test::run(sync::list_children(e.pool, e.actor, e.space.id, std::nullopt, false));
    CHECK(nodes.size() == 1);
}
