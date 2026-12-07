#include "ether/core/config.hpp"

#include <algorithm>
#include <array>
#include <format>
#include <fstream>
#include <optional>
#include <sstream>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#include <scrii.hpp>
#pragma GCC diagnostic pop

namespace ether::core {
namespace {

// Config scripts are data, not programs: the guard is default-deny, so std.* is never installed
// and a config file cannot touch the filesystem or the network.
constexpr auto kConfigLimits = scrii::SandboxLimits{
    1u << 20, // 1 MiB
    100'000,  // steps
    500u,     // milliseconds
};

scrii::scrii make_config_engine() {
    scrii::GuardedConfig guard;
    guard.enabled = true;
    return scrii::scrii(1, kConfigLimits, guard);
}

// Absent field -> std::nullopt (default stands); the engine reports missing
// paths as errors or nil values, both normalised here.
std::optional<scrii::Var> fetch(scrii::scrii& engine, std::initializer_list<std::string> path) {
    try {
        scrii::Var value = engine.at(path);
        if (value.type_of() == scrii::var_type::NONE) {
            return std::nullopt;
        }
        return value;
    } catch (const scrii::ScriptError&) {
        return std::nullopt;
    }
}

std::expected<std::string, config_error> as_string(scrii::Var value, std::string_view what) {
    if (value.type_of() != scrii::var_type::STRING) {
        return std::unexpected(config_error{std::format("{} must be a string", what)});
    }
    try {
        return value.get<std::string>();
    } catch (const scrii::ScriptError& err) {
        return std::unexpected(config_error{std::format("{}: {}", what, err.what())});
    }
}

std::expected<long long, config_error> as_int(scrii::Var value, std::string_view what) {
    try {
        switch (value.type_of()) {
        case scrii::var_type::INT:
            return static_cast<long long>(value.get<int>());
        case scrii::var_type::LONG:
            return value.get<long long>();
        default:
            return std::unexpected(config_error{std::format("{} must be an integer", what)});
        }
    } catch (const scrii::ScriptError& err) {
        return std::unexpected(config_error{std::format("{}: {}", what, err.what())});
    }
}

std::expected<bool, config_error> as_bool(scrii::Var value, std::string_view what) {
    if (value.type_of() != scrii::var_type::BOOLEAN) {
        return std::unexpected(config_error{std::format("{} must be a boolean", what)});
    }
    try {
        return value.get<bool>();
    } catch (const scrii::ScriptError& err) {
        return std::unexpected(config_error{std::format("{}: {}", what, err.what())});
    }
}

// Absent -> default stands; present -> convert and store, or fail.
template <typename T, typename Convert>
std::expected<void, config_error> apply(scrii::scrii& engine,
                                        std::initializer_list<std::string> path,
                                        std::string_view what, T& out, Convert convert) {
    const auto value = fetch(engine, path);
    if (!value) {
        return {};
    }
    auto converted = convert(*value, what);
    if (!converted) {
        return std::unexpected(converted.error());
    }
    out = *std::move(converted);
    return {};
}

std::expected<config, config_error> validate(config cfg) {
    if (cfg.port == 0) {
        return std::unexpected(config_error{"server.port must be between 1 and 65535"});
    }
    if (cfg.workers > 512) {
        return std::unexpected(config_error{"server.workers must be 0 (auto) or at most 512"});
    }

    static constexpr std::array<std::string_view, 7> kLevels{"trace",   "debug", "info",    "warn",
                                                             "warning", "error", "critical"};
    if (std::ranges::find(kLevels, cfg.log_level) == kLevels.end()) {
        return std::unexpected(config_error{
            std::format("log.level must be one of: trace, debug, info, warn, error, critical")});
    }

    if (cfg.storage_root.empty()) {
        return std::unexpected(config_error{"storage.root must not be empty"});
    }
    if (cfg.db_dsn.empty()) {
        return std::unexpected(config_error{"db.dsn must not be empty"});
    }
    if (cfg.tls_cert.empty() != cfg.tls_key.empty()) {
        return std::unexpected(config_error{"tls.cert and tls.key must be set together"});
    }
    return cfg;
}

} // namespace

std::expected<config, config_error> parse_config(const std::string_view scrii_source) {
    scrii::scrii engine = make_config_engine();

    if (const auto run = engine.exec(std::string{scrii_source}); !run.ok()) {
        return std::unexpected(config_error{
            std::format("config script failed: {}: {}", run.status_name(), run.msg())});
    }

    if (!engine.contains("config")) {
        return std::unexpected(
            config_error{"config script must assign a top-level 'config' object"});
    }
    const scrii::Var root = engine.at("config");
    if (root.type_of() != scrii::var_type::OBJECT) {
        return std::unexpected(config_error{"'config' must be an object"});
    }

    config cfg{};

    if (auto r = apply(engine, {"config", "server", "host"}, "server.host", cfg.host, as_string);
        !r) {
        return std::unexpected(r.error());
    }

    long long port = cfg.port;
    if (auto r = apply(engine, {"config", "server", "port"}, "server.port", port, as_int); !r) {
        return std::unexpected(r.error());
    }
    if (port < 1 || port > 65535) {
        return std::unexpected(config_error{"server.port must be between 1 and 65535"});
    }
    cfg.port = static_cast<std::uint16_t>(port);

    long long workers = 0;
    if (auto r = apply(engine, {"config", "server", "workers"}, "server.workers", workers, as_int);
        !r) {
        return std::unexpected(r.error());
    }
    if (workers < 0) {
        return std::unexpected(config_error{"server.workers must not be negative"});
    }
    cfg.workers = static_cast<unsigned>(workers);

    if (auto r = apply(engine, {"config", "log", "level"}, "log.level", cfg.log_level, as_string);
        !r) {
        return std::unexpected(r.error());
    }
    if (auto r = apply(engine, {"config", "log", "json"}, "log.json", cfg.json_logs, as_bool); !r) {
        return std::unexpected(r.error());
    }

    std::string storage_root{cfg.storage_root.string()};
    if (auto r =
            apply(engine, {"config", "storage", "root"}, "storage.root", storage_root, as_string);
        !r) {
        return std::unexpected(r.error());
    }
    cfg.storage_root = storage_root;

    long long zstd_level = cfg.zstd_level;
    if (auto r = apply(engine, {"config", "storage", "zstd_level"}, "storage.zstd_level",
                       zstd_level, as_int);
        !r) {
        return std::unexpected(r.error());
    }
    if (zstd_level < 1 || zstd_level > 19) {
        return std::unexpected(config_error{"storage.zstd_level must be between 1 and 19"});
    }
    cfg.zstd_level = static_cast<int>(zstd_level);

    if (auto r = apply(engine, {"config", "storage", "encryption"}, "storage.encryption",
                       cfg.storage_encryption, as_bool);
        !r) {
        return std::unexpected(r.error());
    }

    long long chunk_min = cfg.chunk_min_kib;
    long long chunk_avg = cfg.chunk_avg_kib;
    long long chunk_max = cfg.chunk_max_kib;
    if (auto r = apply(engine, {"config", "storage", "chunk_min_kib"}, "storage.chunk_min_kib",
                       chunk_min, as_int);
        !r) {
        return std::unexpected(r.error());
    }
    if (auto r = apply(engine, {"config", "storage", "chunk_avg_kib"}, "storage.chunk_avg_kib",
                       chunk_avg, as_int);
        !r) {
        return std::unexpected(r.error());
    }
    if (auto r = apply(engine, {"config", "storage", "chunk_max_kib"}, "storage.chunk_max_kib",
                       chunk_max, as_int);
        !r) {
        return std::unexpected(r.error());
    }
    if (chunk_min < 64 || chunk_avg <= chunk_min || chunk_max <= chunk_avg || chunk_max > 65536) {
        return std::unexpected(
            config_error{"storage chunk sizes must satisfy 64 <= min < avg < max <= 65536 KiB"});
    }
    cfg.chunk_min_kib = static_cast<unsigned>(chunk_min);
    cfg.chunk_avg_kib = static_cast<unsigned>(chunk_avg);
    cfg.chunk_max_kib = static_cast<unsigned>(chunk_max);

    if (auto r = apply(engine, {"config", "web", "root"}, "web.root", cfg.web_root, as_string);
        !r) {
        return std::unexpected(r.error());
    }

    if (auto r = apply(engine, {"config", "db", "dsn"}, "db.dsn", cfg.db_dsn, as_string); !r) {
        return std::unexpected(r.error());
    }

    long long pool_size = cfg.db_pool_size;
    if (auto r = apply(engine, {"config", "db", "pool_size"}, "db.pool_size", pool_size, as_int);
        !r) {
        return std::unexpected(r.error());
    }
    if (pool_size < 1 || pool_size > 64) {
        return std::unexpected(config_error{"db.pool_size must be between 1 and 64"});
    }
    cfg.db_pool_size = static_cast<unsigned>(pool_size);

    if (auto r = apply(engine, {"config", "tls", "cert"}, "tls.cert", cfg.tls_cert, as_string);
        !r) {
        return std::unexpected(r.error());
    }
    if (auto r = apply(engine, {"config", "tls", "key"}, "tls.key", cfg.tls_key, as_string); !r) {
        return std::unexpected(r.error());
    }

    long long health_port = cfg.health_port;
    if (auto r = apply(engine, {"config", "server", "health_port"}, "server.health_port",
                       health_port, as_int);
        !r) {
        return std::unexpected(r.error());
    }
    if (health_port < 0 || health_port > 65535) {
        return std::unexpected(
            config_error{"server.health_port must be 0 (disabled) or between 1 and 65535"});
    }
    cfg.health_port = static_cast<std::uint16_t>(health_port);

    return validate(std::move(cfg));
}

std::expected<config, config_error> load_config(const std::filesystem::path& path) {
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec)) {
        return std::unexpected(
            config_error{std::format("config file not found: {}", path.string())});
    }
    std::ifstream in{path, std::ios::binary};
    if (!in) {
        return std::unexpected(
            config_error{std::format("cannot open config file: {}", path.string())});
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    return parse_config(buffer.str());
}

} // namespace ether::core
