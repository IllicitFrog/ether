#include <algorithm>
#include <boost/asio.hpp>
#include <boost/beast.hpp>
#include <boost/json.hpp>
#include <catch2/catch_test_macros.hpp>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <random>
#include <thread>

#include <ether/api/api.hpp>
#include <ether/client/api.hpp>
#include <ether/client/sync.hpp>
#include <ether/db/migrations.hpp>
#include <ether/http/server.hpp>
#include <ether/store/store.hpp>
#include <ether/sync/routes.hpp>

#include "support.hpp"

namespace db = ether::db;

namespace {

namespace beast = boost::beast;
namespace http = beast::http;
namespace net = boost::asio;

using body_request = http::request<http::string_body>;
using body_response = http::response<http::string_body>;

struct agent_stack {
    ether::http::registry metrics;
    ether::http::router api;
    ether::http::ws_hub hub;
    ether::store::store storage;
    net::io_context io;
    std::unique_ptr<ether::http::server> server;
    std::thread runner;
    std::string port;

    explicit agent_stack(db::pool& pool, const std::filesystem::path& store_root)
        : storage(ether::store::storage_params{.root = store_root,
                                               .zstd_level = 3,
                                               .encryption = true,
                                               .chunking = {64 * 1024, 128 * 1024, 512 * 1024}},
                  pool) {
        ether::test::run(storage.open());
        etherd::wire_api_routes(api, pool, {.time_cost = 1, .memory_kib = 8192, .parallelism = 1});
        ether::sync::wire_sync_routes(api, pool, storage);
        ether::http::ws_config events_ws = ether::sync::make_ws_config(pool);
        server = std::make_unique<ether::http::server>(
            io, ether::http::server::endpoint{"127.0.0.1", 0}, api, metrics, std::nullopt, &hub,
            &events_ws, 9 * 1024 * 1024);
        port = std::to_string(server->port());
        server->start();
        runner = std::thread{[this] { io.run(); }};
    }

    ~agent_stack() {
        server->stop();
        io.stop();
        if (runner.joinable()) {
            runner.join();
        }
    }
};

struct temp_dir {
    std::filesystem::path path;
    explicit temp_dir(const std::string& tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() / (tag + std::to_string(stamp));
        std::filesystem::create_directories(path);
    }
    ~temp_dir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

// Redirects the platform's state-root variable so derived state lands in a
// temp dir, never the user's real one. Process-wide state, but Catch2 runs
// cases and sections sequentially in one process.
struct env_guard {
    explicit env_guard(const std::string& value) {
#if defined(_WIN32)
        put("APPDATA", value);
#else
        put("XDG_STATE_HOME", value);
#endif
    }
    ~env_guard() {
#if defined(_WIN32)
        if (!had_prev_) {
            _putenv("APPDATA="); // empty value removes the variable
            return;
        }
        _putenv(("APPDATA=" + prev_).c_str());
#else
        if (!had_prev_) {
            unsetenv("XDG_STATE_HOME");
            return;
        }
        setenv("XDG_STATE_HOME", prev_.c_str(), 1);
#endif
    }
    env_guard(const env_guard&) = delete;
    env_guard& operator=(const env_guard&) = delete;

  private:
    void put(const std::string& name, const std::string& value) {
        if (const char* prev = std::getenv(name.c_str()); prev != nullptr) {
            had_prev_ = true;
            prev_ = prev;
        }
#if defined(_WIN32)
        _putenv((name + "=" + value).c_str());
#else
        setenv(name.c_str(), value.c_str(), 1);
#endif
    }
    bool had_prev_{false};
    std::string prev_;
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

void write_file(const std::filesystem::path& path, std::span<const std::byte> bytes) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
}

std::vector<std::byte> read_file(const std::filesystem::path& path) {
    std::ifstream in{path, std::ios::binary};
    const std::string data{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    return {reinterpret_cast<const std::byte*>(data.data()),
            reinterpret_cast<const std::byte*>(data.data()) + data.size()};
}

std::vector<std::byte> to_bytes(const std::string& text) {
    return {reinterpret_cast<const std::byte*>(text.data()),
            reinterpret_cast<const std::byte*>(text.data()) + text.size()};
}

ether::client::api_client make_client(const agent_stack& stack) {
    return ether::client::api_client{"127.0.0.1", stack.port};
}

} // namespace

TEST_CASE("sync state derives under the user state root, outside the folder") {
    temp_dir xdg{"ether-xdg-"};
    env_guard guard{xdg.path.string()};
    const auto dir = ether::client::state_dir_for("/mnt/git");
    CHECK(dir.string().starts_with((xdg.path / "ether" / "sync").string()));
    CHECK(dir.filename().string().size() == 16); // blake3 prefix over the path
    // spellings of one folder must land on one state dir
    CHECK(ether::client::state_dir_for("/mnt/git/") == dir);
#if defined(_WIN32) || defined(__APPLE__)
    CHECK(ether::client::state_dir_for("/MNT/GIT") == dir);
#endif
}

TEST_CASE("sync agent pushes a folder and another agent converges") {
    auto pool = ether::test::make_pool_or_skip();
    ether::test::run(pool.migrate(db::embedded_migrations()));
    ether::test::run(pool.exec("TRUNCATE chunks, users, spaces, nodes, versions, journal, "
                               "chunk_refs, shares, grants, groups, group_members CASCADE"));
    temp_dir store{"ether-agentstore-"};
    agent_stack stack{pool, store.path};

    auto api = make_client(stack);
    api.register_account("agent", "correct horse battery");
    api.login("agent", "correct horse battery");
    const auto spaces = api.list_spaces();
    REQUIRE(spaces.empty());
    // create a space through the plain client path used by the tray app
    body_request req{http::verb::post, "/api/v1/spaces", 11};
    req.set(http::field::authorization, "Bearer " + api.token());
    req.set(http::field::content_type, "application/json");
    req.body() = R"({"name":"agent space"})";
    req.prepare_payload();
    net::io_context io;
    beast::tcp_stream stream{io};
    stream.connect(net::ip::tcp::resolver{io}.resolve("127.0.0.1", stack.port));
    http::write(stream, req);
    beast::flat_buffer buffer;
    body_response res;
    http::read(stream, buffer, res);
    REQUIRE(res.result_int() == 201);
    const std::string space_id =
        std::string{boost::json::parse(res.body()).as_object().at("id").as_string()};

    temp_dir dir_a{"ether-agent-a-"};
    temp_dir dir_b{"ether-agent-b-"};
    temp_dir state_root{"ether-agentstate-"};
    env_guard state_env{state_root.path.string()};
    const auto state_a = ether::client::state_dir_for(dir_a.path);
    const auto state_b = ether::client::state_dir_for(dir_b.path);

    SECTION("full round trip: push, converge, update, delete, conflict") {
        const auto big = make_random(300 * 1024, 7);
        const auto small = to_bytes("hello from agent A\n");
        write_file(dir_a.path / "big.bin", big);
        write_file(dir_a.path / "notes.txt", small);
        write_file(dir_a.path / "empty.bin", {});
        write_file(dir_a.path / "sub" / "nested.bin", small);

        ether::client::api_client api_a = make_client(stack);
        api_a.login("agent", "correct horse battery");
        // An index corrupted by a crashed writer must not break the bind:
        // the engine starts it over instead of failing construction.
        write_file(state_a.parent_path() / "index.json", to_bytes("{not json"));
        std::vector<std::uint64_t> progress_samples;
        ether::client::sync_engine engine_a{
            api_a,
            {.root = dir_a.path,
             .space_id = space_id,
             .state_dir = state_a,
             .on_progress = [&progress_samples](const ether::client::sync_engine::stats& s) {
                 progress_samples.push_back(s.pushed_files);
             }}};
        const auto pushed = engine_a.sync_once();
        CHECK(pushed.pushed_files == 4);
        CHECK(pushed.uploaded_chunks >= 3); // 300 KiB spans several chunks
        CHECK(std::filesystem::exists(state_a / "state.json"));
        CHECK(std::filesystem::exists(state_a.parent_path() / "index.json"));
        // the corrupt index was rewritten, not propagated as an error
        boost::system::error_code idx_ec;
        std::ifstream idx{state_a.parent_path() / "index.json"};
        const std::string idx_text{std::istreambuf_iterator<char>{idx},
                                   std::istreambuf_iterator<char>{}};
        CHECK(boost::json::parse(idx_text, idx_ec).is_object());
        CHECK_FALSE(idx_ec.failed());
        // Progress fired per pushed file, monotonically.
        REQUIRE(!progress_samples.empty());
        CHECK(progress_samples.back() == 4);
        CHECK(std::is_sorted(progress_samples.begin(), progress_samples.end()));

        // agent B converges from scratch
        ether::client::api_client api_b = make_client(stack);
        api_b.login("agent", "correct horse battery");
        ether::client::sync_engine engine_b{
            api_b, {.root = dir_b.path, .space_id = space_id, .state_dir = state_b}};
        const auto pulled = engine_b.sync_once();
        CHECK(pulled.pulled_files == 4);
        CHECK(read_file(dir_b.path / "big.bin") == big);
        CHECK(read_file(dir_b.path / "notes.txt") == small);
        CHECK(read_file(dir_b.path / "empty.bin").empty());
        CHECK(read_file(dir_b.path / "sub" / "nested.bin") == small);

        // A edits, adds and removes; B mirrors after one pass each
        const auto edited = to_bytes("updated content\n");
        write_file(dir_a.path / "notes.txt", edited);
        write_file(dir_a.path / "extra.bin", small);
        std::filesystem::remove(dir_a.path / "empty.bin");
        engine_a.sync_once();
        engine_b.sync_once();
        CHECK(read_file(dir_b.path / "notes.txt") == edited);
        CHECK(read_file(dir_b.path / "extra.bin") == small);
        CHECK_FALSE(std::filesystem::exists(dir_b.path / "empty.bin"));

        // simultaneous offline edits to the same file: the server keeps one
        // side as a conflicted copy instead of losing data
        const auto side_a = to_bytes("version from A\n");
        const auto side_b = to_bytes("version from B\n");
        write_file(dir_a.path / "notes.txt", side_a);
        write_file(dir_b.path / "notes.txt", side_b);
        engine_a.sync_once();
        engine_b.sync_once();
        engine_a.sync_once(); // A pulls the conflict copy B created
        bool has_conflict = false;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(dir_a.path / "")) {
            has_conflict = has_conflict || entry.path().filename().string().find(
                                               "conflicted copy") != std::string::npos;
        }
        CHECK(has_conflict);
        const auto remote_now = read_file(dir_b.path / "notes.txt");
        CHECK((remote_now == side_a || remote_now == side_b));
    }

    // The client's response parser previously used Beast's 8 MiB default:
    // anything bigger threw mid-pass and wedged the binding forever (the
    // cursor never passed the file).
    SECTION("a file over the old 8 MiB parser default round-trips") {
        const auto huge = make_random(9 * 1024 * 1024 + 7, 21);
        write_file(dir_a.path / "huge.bin", huge);
        ether::client::api_client api_a = make_client(stack);
        api_a.login("agent", "correct horse battery");
        ether::client::sync_engine engine_a{
            api_a, {.root = dir_a.path, .space_id = space_id, .state_dir = state_a}};
        const auto pushed = engine_a.sync_once();
        CHECK(pushed.pushed_files >= 1);

        ether::client::api_client api_b = make_client(stack);
        api_b.login("agent", "correct horse battery");
        ether::client::sync_engine engine_b{
            api_b, {.root = dir_b.path, .space_id = space_id, .state_dir = state_b}};
        engine_b.sync_once();
        CHECK(read_file(dir_b.path / "huge.bin") == huge);
    }

    SECTION("push-only direction skips the pull pass") {
        // Remote content must not land while the binding is push-only.
        write_file(dir_a.path / "seed.txt", to_bytes("seed\n"));
        ether::client::api_client api_a = make_client(stack);
        api_a.login("agent", "correct horse battery");
        ether::client::sync_engine engine_a{
            api_a, {.root = dir_a.path, .space_id = space_id, .state_dir = state_a}};
        engine_a.sync_once();

        ether::client::api_client api_b = make_client(stack);
        api_b.login("agent", "correct horse battery");
        ether::client::sync_engine push_only{api_b,
                                             {.root = dir_b.path,
                                              .space_id = space_id,
                                              .direction = ether::client::sync_direction::push,
                                              .state_dir = state_b}};
        const auto idle = push_only.sync_once();
        CHECK(idle.pulled_files == 0);
        CHECK_FALSE(std::filesystem::exists(dir_b.path / "seed.txt"));

        // Local work still uploads under push-only.
        write_file(dir_b.path / "local.txt", to_bytes("from b\n"));
        const auto pushed = push_only.sync_once();
        CHECK(pushed.pushed_files == 1);

        // A sees B's file; a pull-only pass brings the seed into B.
        engine_a.sync_once();
        CHECK(std::filesystem::exists(dir_a.path / "local.txt"));
        ether::client::sync_engine pull_only{api_b,
                                             {.root = dir_b.path,
                                              .space_id = space_id,
                                              .direction = ether::client::sync_direction::pull,
                                              .state_dir = state_b}};
        const auto pulled = pull_only.sync_once();
        CHECK(pulled.pulled_files >= 1);
        CHECK(std::filesystem::exists(dir_b.path / "seed.txt"));
    }

    SECTION("a file another account already holds is re-staged, not refused") {
        const auto shared = make_random(200 * 1024, 99);
        write_file(dir_a.path / "shared.bin", shared);
        ether::client::api_client api_a = make_client(stack);
        api_a.login("agent", "correct horse battery");
        ether::client::sync_engine engine_a{
            api_a, {.root = dir_a.path, .space_id = space_id, .state_dir = state_a}};
        REQUIRE(engine_a.sync_once().pushed_files == 1);

        // A second account syncs the same bytes into its own space. The server
        // holds every chunk already, so the probe reports nothing missing and
        // the first commit is refused for want of possession. The pass must
        // then re-send the chunks under this account and commit.
        ether::client::api_client api_c = make_client(stack);
        api_c.register_account("agent-c", "correct horse battery");
        api_c.login("agent-c", "correct horse battery");
        const auto own = api_c.create_space("own space");
        temp_dir dir_c{"ether-agent-c-"};
        write_file(dir_c.path / "shared.bin", shared);
        ether::client::sync_engine engine_c{
            api_c,
            {.root = dir_c.path,
             .space_id = own.id,
             .state_dir = ether::client::state_dir_for(dir_c.path)}};
        const auto pushed = engine_c.sync_once();
        CHECK(pushed.pushed_files == 1);
        CHECK(pushed.errors.empty());
    }
}
