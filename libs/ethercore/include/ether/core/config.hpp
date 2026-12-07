#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace ether::core {

// Runtime configuration, loaded from a scrii script (`ether.scr`) that assigns a top-level
// `config` object on a guarded engine — no stdlib/fs/net, tight budgets, bad configs fail fast.
struct config {
    // [server]
    std::string host{"127.0.0.1"};
    std::uint16_t port{8443};
    unsigned workers{0}; // 0 = one worker per hardware thread

    // [log]
    std::string log_level{"info"};
    bool json_logs{true};

    // [storage]
    std::filesystem::path storage_root{"/var/lib/ether"};
    int zstd_level{3}; // 1..19
    bool storage_encryption{true};
    unsigned chunk_min_kib{1024};
    unsigned chunk_avg_kib{2048};
    unsigned chunk_max_kib{8192};

    // [db]
    std::string db_dsn{"host=/run/postgresql dbname=ether"};
    unsigned db_pool_size{8};

    // [tls] both empty = plain HTTP; cert and key must be set together
    std::string tls_cert;
    std::string tls_key;

    // [server] 0 disables the plain ops listener
    std::uint16_t health_port{8444};

    // [web] filesystem root of the built SPA; empty = web ui disabled
    std::string web_root;
};

struct config_error {
    std::string message;
};

// Parse a configuration script. Absent fields keep their defaults;
// script errors, wrong-typed fields and out-of-range values are errors.
[[nodiscard]] std::expected<config, config_error> parse_config(std::string_view scrii_source);

// Read and parse a configuration file.
[[nodiscard]] std::expected<config, config_error> load_config(const std::filesystem::path& path);

} // namespace ether::core
