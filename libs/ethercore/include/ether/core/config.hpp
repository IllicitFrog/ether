#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>

namespace ether::core {

// etherd runtime configuration.
//
// Loaded from a scrii script (`ether.scr` by default) that assigns a
// top-level `config` object. The script runs on a guarded scrii engine:
// default-deny capabilities (no stdlib, no filesystem, no network) and a
// tight step / memory / wall-clock budget, so a broken or hostile config
// fails fast with a structured error instead of hanging boot.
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

    // [db]
    std::string db_dsn{"host=/run/postgresql dbname=ether"};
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
