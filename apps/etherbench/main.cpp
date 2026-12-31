// etherbench — performance budget harness (M8). Boots the full server stack
// in-process (db + encrypted store + routes), then drives it through the
// real ether::client HTTP path and reports p50/p95/p99 latencies and storage
// throughput. Exit code 1 when a budget is missed.
//
//   etherbench [ops=N] [size_mib=N] [threads=N] [dsn]
//
// Budgets (see docs/performance.md):
//   p95 < 50 ms for small API ops (list, mkdir) — login is excluded since
//   argon2id dominates it by design
//   sustained chunk pipeline throughput >= 125 MiB/s (1 Gbps-class) on loopback

#include <algorithm>
#include <boost/asio.hpp>
#include <boost/json.hpp>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include <ether/api/api.hpp>
#include <ether/auth/password.hpp>
#include <ether/client/api.hpp>
#include <ether/db/migrations.hpp>
#include <ether/db/pool.hpp>
#include <ether/http/server.hpp>
#include <ether/store/store.hpp>
#include <ether/sync/routes.hpp>

namespace {

namespace net = boost::asio;
namespace json = boost::json;
namespace db = ether::db;
namespace http = ether::http;

struct timing_run {
    std::vector<double> samples_ms;
    std::string label;
    double total_bytes{0};
    double seconds{0};

    void add(double ms) { samples_ms.push_back(ms); }

    double percentile(double p) const {
        if (samples_ms.empty()) {
            return 0.0;
        }
        std::vector<double> sorted = samples_ms;
        std::sort(sorted.begin(), sorted.end());
        const auto idx = static_cast<std::size_t>(std::min<double>(
            p * static_cast<double>(sorted.size() - 1), static_cast<double>(sorted.size() - 1)));
        return sorted[idx];
    }
};

double now_ms() {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

std::vector<std::byte> random_bytes(std::size_t n, std::uint32_t seed) {
    // Incompressible payload so zstd cannot flatter the throughput number.
    std::mt19937 rng{seed};
    std::vector<std::byte> out(n);
    auto state = static_cast<std::uint32_t>(rng());
    for (auto& b : out) {
        state = state * 1664525u + 1013904223u;
        b = static_cast<std::byte>(state >> 24);
    }
    return out;
}

void report(const timing_run& run) {
    std::cout << std::left << std::setw(26) << run.label << std::right << " n=" << std::setw(5)
              << run.samples_ms.size() << "  p50=" << std::fixed << std::setprecision(2)
              << std::setw(8) << run.percentile(0.50) << " ms  p95=" << std::setw(8)
              << run.percentile(0.95) << " ms  p99=" << std::setw(8) << run.percentile(0.99)
              << " ms\n";
}

} // namespace

int main(int argc, char** argv) {
    std::size_t ops = 200;
    std::size_t size_mib = 8;
    std::size_t threads = 4;
    std::string dsn = "host=/run/postgresql dbname=ether_test";
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        auto val = [&arg](const char* prefix) -> std::optional<std::string> {
            const std::string p = prefix;
            if (arg.rfind(p, 0) == 0) {
                return arg.substr(p.size());
            }
            return std::nullopt;
        };
        const auto opt = val("ops=");
        const auto sz = val("size_mib=");
        const auto thr = val("threads=");
        if (opt) {
            ops = std::stoull(*opt);
        } else if (sz) {
            size_mib = std::stoull(*sz);
        } else if (thr) {
            threads = std::stoull(*thr);
        } else {
            dsn = arg;
        }
    }

    db::pool pool{dsn, static_cast<unsigned>(threads + 2)};
    net::co_spawn(net::system_executor{}, pool.migrate(db::embedded_migrations()), net::use_future)
        .get();

    const auto bench_root =
        std::filesystem::temp_directory_path() / ("ether-bench-" + std::to_string(::getpid()));
    std::filesystem::create_directories(bench_root);
    // A throwaway store on the shared test database: earlier runs left chunk
    // rows whose objects live elsewhere, so the startup checks cannot apply.
    ether::store::store storage(
        ether::store::storage_params{.root = bench_root,
                                     .zstd_level = 3,
                                     .encryption = true,
                                     .chunking = {64 * 1024, 256 * 1024, 1024 * 1024},
                                     .shared_database = true},
        pool);
    net::co_spawn(net::system_executor{}, storage.open(), net::use_future).get();

    http::registry metrics;
    http::router routes;
    http::ws_hub hub;
    etherd::wire_api_routes(
        routes, pool, ether::auth::password_params{},
        etherd::auth_limits{.login_per_min = 1'000'000, .register_per_min = 1'000'000});
    ether::sync::wire_sync_routes(routes, pool, storage);

    net::io_context io;
    http::server server{io,           http::server::endpoint{"127.0.0.1", 0},
                        routes,       metrics,
                        std::nullopt, &hub,
                        nullptr,      64ull * 1024 * 1024};
    const std::string port = std::to_string(server.port());
    server.start();
    std::vector<std::thread> runners;
    for (std::size_t i = 0; i < threads; ++i) {
        runners.emplace_back([&io] { io.run(); });
    }

    int failures = 0;
    try {
        // Fresh bench identity: wipe users, then register + login + space.
        net::co_spawn(net::system_executor{}, pool.exec("TRUNCATE users, sessions CASCADE"),
                      net::use_future)
            .get();
        ether::client::api_client api{"127.0.0.1", port};
        const auto stamp = std::to_string(now_ms());
        const std::string username = "bench-" + stamp;
        api.register_account(username, "bench pass 123");
        api.login(username, "bench pass 123");
        const auto space = api.create_space("bench-" + stamp);

        // --- small API ops: p95 < 50 ms ------------------------------------
        timing_run login_run{.samples_ms = {}, .label = "login"};
        timing_run list_run{.samples_ms = {}, .label = "list children"};
        timing_run mkdir_run{.samples_ms = {}, .label = "mkdir"};
        for (std::size_t i = 0; i < ops; ++i) {
            double t0 = now_ms();
            api.login(username, "bench pass 123");
            login_run.add(now_ms() - t0);

            t0 = now_ms();
            (void)api.list_children(space.id, std::nullopt);
            list_run.add(now_ms() - t0);

            t0 = now_ms();
            (void)api.mkdir(space.id, std::nullopt, "d" + std::to_string(i));
            mkdir_run.add(now_ms() - t0);
        }
        report(login_run);
        report(list_run);
        report(mkdir_run);

        // --- chunk pipeline throughput -------------------------------------
        // A UNIQUE incompressible file per iteration: identical payloads
        // dedupe to zero chunk uploads after the first, measuring the commit
        // path instead of the pipeline.
        const auto src = bench_root / "payload.bin";
        timing_run up_run{.samples_ms = {}, .label = "upload " + std::to_string(size_mib) + " MiB"};
        timing_run down_run{.samples_ms = {},
                            .label = "download " + std::to_string(size_mib) + " MiB"};
        for (std::size_t i = 0; i < std::max<std::size_t>(ops / 10, 5); ++i) {
            const auto payload =
                random_bytes(size_mib * 1024 * 1024, static_cast<std::uint32_t>(42 + i));
            const auto path = bench_root / ("up" + std::to_string(i) + ".bin");
            {
                std::ofstream out{path, std::ios::binary};
                out.write(reinterpret_cast<const char*>(payload.data()),
                          static_cast<std::streamsize>(payload.size()));
            }
            double t0 = now_ms();
            const auto node =
                api.upload_file(path, space.id, std::nullopt, std::nullopt, std::nullopt);
            up_run.add(now_ms() - t0);

            t0 = now_ms();
            std::uint64_t pulled = 0;
            api.download_to(node.node.id, [&](std::span<const std::byte> chunk) {
                pulled += chunk.size();
                return true;
            });
            down_run.add(now_ms() - t0);
            if (pulled != payload.size()) {
                std::cerr << "download size mismatch\n";
                ++failures;
            }
            std::filesystem::remove(path);
        }
        const double mib = static_cast<double>(size_mib);
        const auto mean_ms = [](const std::vector<double>& v) {
            const double sum = std::accumulate(v.begin(), v.end(), 0.0);
            return v.empty() ? 0.0 : sum / static_cast<double>(v.size());
        };
        // Total bytes over total time: size / (mean_ms / 1000). The old
        // size * samples / mean counted each sample's bytes n times, so the
        // reported number inflated by the sample count.
        const double up_mbps =
            up_run.samples_ms.empty() ? 0.0 : mib / (mean_ms(up_run.samples_ms) / 1000.0);
        const double down_mbps =
            down_run.samples_ms.empty() ? 0.0 : mib / (mean_ms(down_run.samples_ms) / 1000.0);
        report(up_run);
        report(down_run);
        std::cout << std::left << std::setw(26) << "throughput" << std::right
                  << "  upload=" << std::fixed << std::setprecision(1) << std::setw(8) << up_mbps
                  << " MiB/s  download=" << std::setw(8) << down_mbps << " MiB/s\n";

        // --- budget verdict --------------------------------------------------
        // login is intentionally excluded: argon2id dominates its latency by
        // design (brute-force cost), not by server overhead.
        for (const auto* run : {&list_run, &mkdir_run}) {
            if (run->percentile(0.95) >= 50.0) {
                std::cout << "FAIL: " << run->label << " p95 " << run->percentile(0.95)
                          << " ms >= 50 ms budget\n";
                ++failures;
            }
        }
        if (up_mbps < 125.0 || down_mbps < 125.0) {
            std::cout << "FAIL: throughput below 125 MiB/s budget (see above)\n";
            ++failures;
        }
        if (failures == 0) {
            std::cout << "PASS: all performance budgets met\n";
        }
    } catch (const std::exception& err) {
        std::cerr << "etherbench: " << err.what() << "\n";
        failures = 1;
    }

    server.stop();
    io.stop();
    for (auto& t : runners) {
        t.join();
    }
    std::error_code ec;
    std::filesystem::remove_all(bench_root, ec);
    return failures == 0 ? 0 : 1;
}
