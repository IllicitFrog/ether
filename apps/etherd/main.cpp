#include <boost/asio.hpp>
#include <csignal>
#include <filesystem>
#include <print>
#include <string>
#include <string_view>
#include <thread>

#include <spdlog/spdlog.h>

#include <ether/core/config.hpp>
#include <ether/core/log.hpp>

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

asio::awaitable<int> amain(const ether::core::config& cfg) {
    const unsigned workers = cfg.workers != 0 ? cfg.workers : std::thread::hardware_concurrency();
    spdlog::info("etherd {} — ready (host={}, port={}, workers={})", ETHER_VERSION, cfg.host,
                 cfg.port, workers);

    co_await wait_for_stop();
    spdlog::info("shutdown signal received — stopping");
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

    // M0 skeleton: a single io_context parked on the stop signal. Per-core
    // sharding and the HTTP/WS frontend arrive in M1.
    asio::io_context io;
    auto exit_code = asio::co_spawn(io, amain(cfg), asio::use_future);
    io.run();
    return exit_code.get();
}
