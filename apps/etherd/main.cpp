#include <boost/asio/ssl.hpp>
#include <boost/url.hpp>
#include <chrono>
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
#include <ether/auth/sessions.hpp>
#include <ether/core/config.hpp>
#include <ether/core/log.hpp>
#include <ether/db/migrations.hpp>
#include <ether/db/pool.hpp>
#include <ether/http/metrics.hpp>
#include <ether/http/problem.hpp>
#include <ether/http/server.hpp>
#include <ether/http/static.hpp>
#include <ether/store/store.hpp>
#include <ether/sync/federation.hpp>
#include <ether/sync/notifier.hpp>
#include <ether/sync/repo.hpp>
#include <ether/sync/routes.hpp>
#include <spdlog/spdlog.h>

namespace asio = boost::asio;

namespace {

constexpr std::string_view kDefaultConfigPath = "ether.toml";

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

// Hourly retention sweep: prune stale versions, then collect dead chunks.
// Each phase runs isolated — one failing purge must not take down the
// detached coroutine (an escaping exception terminates the process) nor
// starve the other phases until the next tick. The shared timer is cancelled
// on shutdown so io.run() can drain.
asio::awaitable<void> retention_loop(ether::db::pool& pool, ether::store::store& storage,
                                     std::shared_ptr<asio::steady_timer> timer) {
    const auto phase = [](std::string_view name, auto&& fn) -> asio::awaitable<void> {
        try {
            co_await fn();
        } catch (const std::exception& err) {
            spdlog::error("retention: {} failed: {}", name, err.what());
        }
    };
    for (;;) {
        std::int64_t purged_spaces = 0;
        std::int64_t purged_users = 0;
        std::int64_t purged_trash = 0;
        co_await phase("version prune", [&]() -> asio::awaitable<void> {
            const auto removed = co_await ether::sync::enforce_retention_all(pool, storage);
            if (removed > 0) {
                spdlog::info("retention: pruned {} versions", removed);
            }
        });
        co_await phase("space purge", [&]() -> asio::awaitable<void> {
            purged_spaces = co_await ether::sync::purge_expired_spaces(pool);
        });
        co_await phase("user purge", [&]() -> asio::awaitable<void> {
            purged_users = co_await ether::sync::purge_expired_users(pool);
        });
        co_await phase("trash purge", [&]() -> asio::awaitable<void> {
            purged_trash = co_await ether::sync::purge_expired_trash(pool);
        });
        co_await phase("notification expiry", [&]() -> asio::awaitable<void> {
            const auto purged_notes = co_await ether::sync::purge_expired_notifications(pool);
            if (purged_notes > 0) {
                spdlog::info("retention: expired {} notifications", purged_notes);
            }
        });
        co_await phase("login throttle prune", [&]() -> asio::awaitable<void> {
            // Rows for names nobody tries anymore would otherwise live forever.
            co_await pool.query(
                "DELETE FROM login_throttles WHERE updated_at < now() - interval '30 days'");
        });
        co_await phase("session prune", [&]() -> asio::awaitable<void> {
            const auto removed = co_await ether::auth::prune_expired_sessions(pool);
            if (removed > 0) {
                spdlog::info("retention: pruned {} expired sessions", removed);
            }
        });
        if (purged_spaces > 0 || purged_users > 0 || purged_trash > 0) {
            spdlog::info("retention: purged {} spaces, {} users past grace, {} trashed nodes",
                         purged_spaces, purged_users, purged_trash);
        }
        // Gc every pass: uncommitted uploads sit at refcount 0 until the
        // one-day TTL (which already protects in-flight uploads).
        std::uint64_t collected = 0;
        co_await phase("chunk gc",
                       [&]() -> asio::awaitable<void> { collected = co_await storage.gc(); });
        if (collected > 0) {
            spdlog::info("retention: collected {} orphaned chunks", collected);
        }
        timer->expires_after(std::chrono::hours{1});
        boost::system::error_code ec;
        co_await timer->async_wait(asio::redirect_error(asio::use_awaitable, ec));
        if (ec == asio::error::operation_aborted) {
            co_return;
        }
    }
}

// Feed poller: every minute, offer each due feed a fetch. fetch_due_feeds
// records per-feed trouble in the feed row itself, so a broken feed shows on
// the page; an escaping error here would only mean the database hiccuped,
// and the next tick retries. Cancelled on shutdown like the retention sweep.
asio::awaitable<void> feed_loop(ether::db::pool& pool, std::shared_ptr<asio::steady_timer> timer) {
    for (;;) {
        timer->expires_after(std::chrono::minutes{1});
        boost::system::error_code ec;
        co_await timer->async_wait(asio::redirect_error(asio::use_awaitable, ec));
        if (ec == asio::error::operation_aborted) {
            co_return;
        }
        try {
            const auto fetched = co_await ether::sync::fetch_due_feeds(pool);
            if (fetched > 0) {
                spdlog::info("feeds: fetched {} due feeds", fetched);
            }
        } catch (const std::exception& err) {
            spdlog::error("feeds: pass failed: {}", err.what());
        }
    }
}

// Audio transport: every second, advance playing players whose extrapolated
// position passed their track's end. State changes stay editor-driven; the
// loop only fires the transition no editor is around to press (track ended).
// Cancelled on shutdown like the other sweeps.
asio::awaitable<void> audio_loop(ether::db::pool& pool, std::shared_ptr<asio::steady_timer> timer) {
    for (;;) {
        timer->expires_after(std::chrono::seconds{1});
        boost::system::error_code ec;
        co_await timer->async_wait(asio::redirect_error(asio::use_awaitable, ec));
        if (ec == asio::error::operation_aborted) {
            co_return;
        }
        try {
            co_await ether::sync::advance_audio_players(pool);
        } catch (const std::exception& err) {
            spdlog::error("audio: advance pass failed: {}", err.what());
        }
    }
}

asio::awaitable<int> amain(asio::io_context& io, const ether::core::config& cfg,
                           ether::db::pool& pool, ether::store::store& storage,
                           ether::http::registry& metrics, ether::http::ws_hub& hub,
                           std::optional<std::reference_wrapper<asio::ssl::context>> tls) {
    co_await pool.migrate(ether::db::embedded_migrations());
    spdlog::info("database schema up to date");

    // Fresh installs get a default admin (username "admin", password
    // "admin123") whose first login forces a password change.
    if (auto seeded = co_await ether::auth::ensure_default_admin(
            pool, ether::auth::hash_password("admin123", ether::auth::password_params{}));
        seeded.has_value()) {
        spdlog::info("seeded default admin {} — change its password on first login",
                     seeded->username);
    }

    co_await storage.open();
    spdlog::info(
        "storage ready (encryption {}, chunks {}-{} KiB, {}, {} chunk(s) verified on disk)",
        storage.encrypted() ? "on" : "off", cfg.chunk_min_kib, cfg.chunk_max_kib,
        cfg.storage_root.string(), storage.verified_chunks());

    ether::http::router api_routes;
    const auto ws_tickets = std::make_shared<etherd::ws_tickets>();
    etherd::wire_api_routes(api_routes, pool, ether::auth::password_params{},
                            etherd::auth_limits{.min_password_len = cfg.min_password_len,
                                                .open_registration = cfg.open_registration},
                            ws_tickets);
    // Peers live in the database (admin request/approve) — nothing federation-shaped in the
    // config beyond this identity domain.
    std::optional<ether::fed::instance> fed;
    if (!cfg.server_domain.empty()) {
        auto peers =
            co_await pool.query("SELECT domain, public_key, pair, mode FROM federation_peers");
        std::vector<ether::fed::friend_pin> pins;
        for (const auto& row : peers.rows) {
            ether::fed::friend_pin pin{.domain = *row.cells[0],
                                       .pair = row.cells[2].value_or("client"),
                                       .mode = row.cells[3].value_or("social"),
                                       .public_key_b64 = row.cells[1].value_or(""),
                                       .fingerprint = ""};
            pin.fingerprint = ether::fed::peer_fingerprint(pin.public_key_b64);
            if (!pin.public_key_b64.empty()) {
                pins.push_back(std::move(pin));
            }
        }
        fed.emplace(ether::fed::instance::from_pins, cfg.storage_root.string(), cfg.server_domain,
                    std::move(pins));
        ether::fed::wire_federation_routes(api_routes, pool, *fed);
        ether::fed::wire_federation_admin(api_routes, pool, *fed);
        for (const auto& peer : fed->friends()) {
            spdlog::info("federation peer {} ({}, key {})", peer.domain, peer.pair,
                         peer.fingerprint);
        }
    }
    ether::sync::wire_sync_routes(api_routes, pool, storage, fed.has_value() ? &*fed : nullptr,
                                  &hub);
    ether::sync::wire_dr_routes(api_routes, pool, storage);
    ether::sync::wire_client_routes(api_routes, ETHER_VERSION);
    ether::sync::wire_wopi_routes(api_routes, pool, storage, cfg.office_url, cfg.office_wopi_url,
                                  cfg.office_jwt_secret, cfg.office_proxy);
    if (!cfg.office_url.empty()) {
        spdlog::info("office editing via {} (wopi {})", cfg.office_url, cfg.office_wopi_url);
    }
    if (!cfg.web_root.empty() && std::filesystem::is_directory(cfg.web_root)) {
        // The draw.io webapp as a frameable subtree (web.drawio_dir, default
        // web_root/drawio); registered first — /{a} catch-alls would swallow it.
        const std::filesystem::path diagrams_root =
            cfg.drawio_dir.empty() ? std::filesystem::path(cfg.web_root) / "drawio"
                                   : std::filesystem::path(cfg.drawio_dir);
        if (std::filesystem::is_directory(diagrams_root)) {
            ether::http::serve_subtree(api_routes, "/diagrams", diagrams_root);
            spdlog::info("diagrams editor served from {}", diagrams_root.string());
        } else {
            // Keep the subtree out of the SPA catch-alls so the web UI's
            // editor probe sees a clean miss instead of index.html.
            for (const char* pattern :
                 {"/diagrams", "/diagrams/{a}", "/diagrams/{a}/{b}", "/diagrams/{a}/{b}/{c}",
                  "/diagrams/{a}/{b}/{c}/{d}", "/diagrams/{a}/{b}/{c}/{d}/{e}"}) {
                const auto unavailable = [](const ether::http::request&,
                                            const ether::http::router::params&)
                    -> asio::awaitable<ether::http::response> {
                    co_return ether::http::make_problem(
                        boost::beast::http::status::not_implemented,
                        "Diagram editing not configured",
                        "this server has no draw.io webapp in its web root");
                };
                api_routes.add(boost::beast::http::verb::get, pattern, unavailable);
                api_routes.add(boost::beast::http::verb::head, pattern, unavailable);
            }
        }
        // The Windows tray installer, served at the filename the web ui's
        // download chip links so it can live outside the web root.
        if (!cfg.tray_exe.empty()) {
            if (std::filesystem::is_regular_file(cfg.tray_exe)) {
                ether::http::serve_file(api_routes, "/ether-tray-setup-x64.exe", cfg.tray_exe);
                spdlog::info("windows tray installer served from {}", cfg.tray_exe);
            } else {
                spdlog::warn("web.tray_exe points at a missing file: {}", cfg.tray_exe);
            }
        }
        // The macOS tray dmg — same arrangement, mac browsers only.
        if (!cfg.tray_dmg.empty()) {
            if (std::filesystem::is_regular_file(cfg.tray_dmg)) {
                ether::http::serve_file(api_routes, "/ether-tray-mac.dmg", cfg.tray_dmg);
                spdlog::info("macos tray dmg served from {}", cfg.tray_dmg);
            } else {
                spdlog::warn("web.tray_dmg points at a missing file: {}", cfg.tray_dmg);
            }
        }
        // The editor service is the one CSP exception: its origin is allowed
        // as a frame src / form action so the SPA can embed it.
        std::string editor_origin;
        if (const auto parsed = boost::urls::parse_uri(cfg.office_url); parsed.has_value()) {
            editor_origin =
                std::string{parsed->scheme()} + "://" + std::string{parsed->encoded_authority()};
        }
        ether::http::serve_directory(api_routes, cfg.web_root, editor_origin);
        spdlog::info("web ui served from {}", cfg.web_root);
    }
    ether::http::ws_config events_ws = ether::sync::make_ws_config(
        pool, &hub,
        [tickets = std::shared_ptr<etherd::ws_tickets>(ws_tickets)](const std::string& ticket) {
            return tickets->consume(ticket);
        });
    // Boot prune: shadows of unpinned domains go (mirrors and grants with them) unless the
    // social graph or a conversation still references them; only the identity owner prunes.
    if (!cfg.server_domain.empty() && fed.has_value()) {
        std::vector<std::string> keep_domains;
        keep_domains.reserve(fed->friends().size() + 8);
        for (const auto& peer : fed->friends()) {
            keep_domains.push_back(peer.domain);
        }
        for (const auto& kept : co_await ether::sync::federation_keep_domains(pool)) {
            keep_domains.push_back(kept);
        }
        const auto pruned = co_await ether::sync::prune_federation_shadows(pool, keep_domains);
        if (pruned > 0) {
            spdlog::info("pruned {} federation shadow account(s) for removed friends", pruned);
        }
    }
    ether::http::router ops_routes;
    etherd::wire_ops_routes(ops_routes, pool, metrics);

    // Same-origin office proxy: /office/* forwards to the documentserver
    // so the editor rides this listener's TLS with no external front.
    std::optional<ether::http::proxy::target> office_proxy;
    if (cfg.office_proxy) {
        if (const auto parsed = boost::urls::parse_uri(cfg.office_url); parsed.has_value()) {
            office_proxy.emplace(ether::http::proxy::target{
                .prefix = "/office/",
                .host = std::string{parsed->host()},
                .port = static_cast<std::uint16_t>(
                    parsed->port_number() != 0
                        ? parsed->port_number()
                        : (parsed->scheme_id() == boost::urls::scheme::https ? 443u : 80u))});
        } else {
            // config validate() rejects this; skipping with a loud error
            // beats dereferencing an empty optional at startup.
            spdlog::error("office.proxy set but office.url is not a parseable URL: {}",
                          cfg.office_url);
        }
    }

    // Chunk uploads carry one compressed chunk (<= max chunk + envelope slack).
    // Recipe import bundles and chat attachment uploads ride the same listener
    // with bigger body caps: the override applies only to its suffix, not the
    // API at large.
    ether::http::server api_server{
        io,
        {cfg.host, cfg.port},
        api_routes,
        metrics,
        tls,
        &hub,
        &events_ws,
        (cfg.chunk_max_kib + 1024u) * 1024u,
        office_proxy.has_value() ? &*office_proxy : nullptr,
        {{"/recipes/import", 256u * 1024u * 1024u}, {"/attachments", 16u * 1024u * 1024u}},
        fed.has_value() ? &*fed : nullptr};
    ether::http::server ops_server{io, {"127.0.0.1", cfg.health_port}, ops_routes, metrics};
    api_server.start();
    if (cfg.health_port != 0) {
        ops_server.start();
    }
    auto retention_timer = std::make_shared<asio::steady_timer>(io);
    asio::co_spawn(io, retention_loop(pool, storage, retention_timer), asio::detached);
    std::shared_ptr<asio::steady_timer> federation_clock;
    std::shared_ptr<asio::steady_timer> pairing_clock;
    if (fed.has_value()) {
        // The loop owns this clock: cancelling it on shutdown stops the loop, so io.run() can
        // drain instead of hanging until systemd's SIGKILL.
        federation_clock = std::make_shared<asio::steady_timer>(io);
        fed->attach_clock(federation_clock);
        asio::co_spawn(io, ether::fed::client_loop(io, *fed, pool, federation_clock),
                       asio::detached);
        // Outbound pairing requests poll for approval on their own clock:
        // approvals are human, so the cadence is slow and unbounded.
        pairing_clock = std::make_shared<asio::steady_timer>(io);
        asio::co_spawn(io, ether::fed::pairing_loop(io, *fed, pool, pairing_clock), asio::detached);
    }
    auto feeds_timer = std::make_shared<asio::steady_timer>(io);
    asio::co_spawn(io, feed_loop(pool, feeds_timer), asio::detached);
    auto audio_timer = std::make_shared<asio::steady_timer>(io);
    asio::co_spawn(io, audio_loop(pool, audio_timer), asio::detached);
    spdlog::info("etherd {} — ready (api {}:{} {}, ops {})", ETHER_VERSION, cfg.host, cfg.port,
                 tls.has_value() ? "tls" : "plain",
                 cfg.health_port != 0 ? std::to_string(ops_server.port()) : "disabled");

    co_await wait_for_stop();
    spdlog::info("shutdown signal received — stopping");
    retention_timer->cancel();
    if (pairing_clock != nullptr) {
        pairing_clock->cancel();
    }
    if (fed.has_value()) {
        fed->shutdown(); // marks the abort below as the loop's exit
    }
    if (federation_clock != nullptr) {
        federation_clock->cancel();
    }
    feeds_timer->cancel();
    audio_timer->cancel();
    api_server.stop();
    if (cfg.health_port != 0) {
        ops_server.stop();
    }
    // A websocket or editor tunnel with its deadline disabled would hold
    // io.run() open forever; after a short grace, stop the loop outright.
    asio::co_spawn(
        io,
        [&io]() -> asio::awaitable<void> {
            asio::steady_timer grace{io};
            grace.expires_after(std::chrono::milliseconds{500});
            co_await grace.async_wait(asio::use_awaitable);
            io.stop();
        },
        asio::detached);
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
        pool.emplace(cfg.db_dsn, cfg.db_pool_size, cfg.db_synchronous_commit);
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
    ether::http::ws_hub hub;
    ether::sync::notifier journal_notifier{cfg.db_dsn, hub};
    journal_notifier.start();
    auto tls_ref = tls.has_value() ? std::optional{std::ref(*tls)} : std::nullopt;
    auto exit_code = asio::co_spawn(io, amain(io, cfg, *pool, *storage, metrics, hub, tls_ref),
                                    asio::use_future);
    io.run();
    journal_notifier.stop();
    try {
        return exit_code.get();
    } catch (const std::exception& err) {
        // A refusal at startup (storage that does not match the database) is a
        // clean exit carrying the reason, not an abort that buries it.
        spdlog::error("startup failed: {}", err.what());
        return 1;
    }
}
