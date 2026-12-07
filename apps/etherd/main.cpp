#include <boost/asio/ssl.hpp>
#include <csignal>
#include <filesystem>
#include <functional>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <thread>

#include <ether/api/api.hpp>
#include <ether/auth/password.hpp>
#include <ether/core/config.hpp>
#include <ether/core/log.hpp>
#include <ether/db/migrations.hpp>
#include <ether/db/pool.hpp>
#include <ether/http/metrics.hpp>
#include <ether/http/server.hpp>
#include <ether/store/store.hpp>
#include <spdlog/spdlog.h>

namespace asio = boost::asio;

namespace {

constexpr std::string_view kDefaultConfigPath = "ether.scr";

void print_usage() {
    std::print(stderr, "usage: etherd [--config PATH] [--check] [--version]\n");
}

asio::awaitable<void> wait_for_stop() {
    auto executor = co_await asio::this_coro::executor;
    asio::signal_set signals{executor, SIGINT, SIGTERM};
    co_await signals.async_wait(asio::use_awaitable);
}

std::optional<asio::ssl::context> make_tls_context(const ether::core::config& cfg) {
    asio::ssl::context ctx{asio::ssl::context::tls_server};
    ctx.set_options(asio::ssl::context::default_workarounds | asio::ssl::context::no_sslv2 |
                    asio::ssl::context::no_sslv3 | asio::ssl::context::no_tlsv1 |
                    asio::ssl::context::no_tlsv1_1);
    ctx.use_certificate_chain_file(cfg.tls_cert);
    ctx.use_private_key_file(cfg.tls_key, asio::ssl::context::file_format::pem);
    return ctx;
}

asio::awaitable<int> amain(asio::io_context& io, const ether::core::config& cfg,
                           ether::db::pool& pool, ether::store::store& storage,
                           ether::http::registry& metrics,
                           std::optional<std::reference_wrapper<asio::ssl::context>> tls) {
    co_await pool.migrate(ether::db::embedded_migrations());
    spdlog::info("database schema up to date");

    co_await storage.open();
    spdlog::info("storage ready (encryption {}, chunks {}-{} KiB, {})",
                 storage.encrypted() ? "on" : "off", cfg.chunk_min_kib, cfg.chunk_max_kib,
                 cfg.storage_root.string());

    ether::http::router api_routes;
    etherd::wire_api_routes(api_routes, pool, ether::auth::password_params{});
    ether::http::router ops_routes;
    etherd::wire_ops_routes(ops_routes, pool, metrics);

    ether::http::server api_server{io, {cfg.host, cfg.port}, api_routes, metrics, tls};
    ether::http::server ops_server{io, {"127.0.0.1", cfg.health_port}, ops_routes, metrics};
    api_server.start();
    if (cfg.health_port != 0) {
        ops_server.start();
    }

    spdlog::info("etherd {} — ready (api {}:{} {}, ops {})", ETHER_VERSION, cfg.host, cfg.port,
                 tls.has_value() ? "tls" : "plain",
                 cfg.health_port != 0 ? std::to_string(ops_server.port()) : "disabled");

    co_await wait_for_stop();
    spdlog::info("shutdown signal received — stopping");
    api_server.stop();
    if (cfg.health_port != 0) {
        ops_server.stop();
    }
    co_return 0;
}

} // namespace

int main(int argc, char* argv[]) {
    std::filesystem::path config_path{kDefaultConfigPath};
    bool explicit_config = false;
    bool check_only = false;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg{argv[i]};
        if (arg == "--config" && i + 1 < argc) {
            config_path = argv[++i];
            explicit_config = true;
        } else if (arg == "--check") {
            check_only = true;
        } else if (arg == "--version") {
            std::print("etherd {}\n", ETHER_VERSION);
            return 0;
        } else {
            print_usage();
            return 2;
        }
    }

    ether::core::config cfg;
    if (explicit_config || std::filesystem::exists(config_path)) {
        auto loaded = ether::core::load_config(config_path);
        if (!loaded) {
            std::print(stderr, "etherd: {}\n", loaded.error().message);
            return 1;
        }
        cfg = std::move(*loaded);
    }

    ether::core::log::init(cfg);

    if (check_only) {
        spdlog::info("configuration OK ({})", config_path.string());
        return 0;
    }

    std::optional<ether::db::pool> pool;
    try {
        pool.emplace(cfg.db_dsn, cfg.db_pool_size);
    } catch (const std::exception& err) {
        std::print(stderr, "etherd: {}\n", err.what());
        return 1;
    }

    ether::store::storage_params storage_params;
    storage_params.root = cfg.storage_root;
    storage_params.zstd_level = cfg.zstd_level;
    storage_params.encryption = cfg.storage_encryption;
    storage_params.chunking = {cfg.chunk_min_kib * 1024u, cfg.chunk_avg_kib * 1024u,
                               cfg.chunk_max_kib * 1024u};
    std::optional<ether::store::store> storage;
    try {
        storage.emplace(std::move(storage_params), *pool);
    } catch (const std::exception& err) {
        std::print(stderr, "etherd: storage: {}\n", err.what());
        return 1;
    }

    std::optional<asio::ssl::context> tls;
    if (!cfg.tls_cert.empty()) {
        try {
            tls = make_tls_context(cfg);
        } catch (const std::exception& err) {
            std::print(stderr, "etherd: tls: {}\n", err.what());
            return 1;
        }
    }

    ether::http::registry metrics;
    asio::io_context io;
    auto tls_ref = tls.has_value() ? std::optional{std::ref(*tls)} : std::nullopt;
    auto exit_code =
        asio::co_spawn(io, amain(io, cfg, *pool, *storage, metrics, tls_ref), asio::use_future);
    io.run();
    return exit_code.get();
}
