#include "ether/core/config.hpp"

#include <algorithm>
#include <array>
#include <expected>
#include <format>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#include <toml++/toml.hpp>
#pragma GCC diagnostic pop

namespace ether::core {
namespace {

// Field readers: absent -> nullopt (default stands); present -> convert, or fail.
// All errors carry the dotted TOML key so operators can find the offender.
std::expected<std::optional<std::string>, config_error> opt_string(const toml::table& tbl,
                                                                   std::string_view path) {
    const toml::node_view<const toml::node> node = tbl.at_path(path);
    if (!node) {
        return std::optional<std::string>{};
    }
    if (auto value = node.value<std::string>()) {
        return std::optional<std::string>{*value};
    }
    return std::unexpected(config_error{std::format("{} must be a string", path)});
}

std::expected<std::optional<std::int64_t>, config_error> opt_int(const toml::table& tbl,
                                                                 std::string_view path) {
    const toml::node_view<const toml::node> node = tbl.at_path(path);
    if (!node) {
        return std::optional<std::int64_t>{};
    }
    if (auto value = node.value<std::int64_t>()) {
        return std::optional<std::int64_t>{*value};
    }
    return std::unexpected(config_error{std::format("{} must be an integer", path)});
}

std::expected<std::optional<bool>, config_error> opt_bool(const toml::table& tbl,
                                                          std::string_view path) {
    const toml::node_view<const toml::node> node = tbl.at_path(path);
    if (!node) {
        return std::optional<bool>{};
    }
    if (auto value = node.value<bool>()) {
        return std::optional<bool>{*value};
    }
    return std::unexpected(config_error{std::format("{} must be a boolean", path)});
}

// `[[friends]]` array of tables: domain + keys + pair ("client" dials out,
// "server" listens). Validated now; federation traffic comes later.
std::expected<std::optional<std::vector<friend_server>>, config_error>
parse_friends(const toml::table& tbl) {
    const toml::node_view<const toml::node> node = tbl.at_path("friends");
    if (!node) {
        return std::optional<std::vector<friend_server>>{};
    }
    const auto* arr = node.as_array();
    if (arr == nullptr) {
        return std::unexpected(config_error{"friends must be an array of tables"});
    }
    std::vector<friend_server> out;
    for (const auto& entry : *arr) {
        const auto* table = entry.as_table();
        if (table == nullptr) {
            return std::unexpected(config_error{"friends entries must be tables"});
        }
        friend_server friend_;
        if (auto domain = table->at_path("domain").value<std::string>()) {
            friend_.domain = *domain;
        }
        if (friend_.domain.empty()) {
            return std::unexpected(config_error{"friends[].domain must be a non-empty string"});
        }
        if (friend_.domain.find("://") != std::string::npos ||
            friend_.domain.find(' ') != std::string::npos) {
            return std::unexpected(config_error{
                std::format("friends[{}].domain must be a bare host or host:port", out.size())});
        }
        if (auto keys = table->at_path("keys").value<std::string>()) {
            friend_.keys = *keys;
        }
        if (auto pair = table->at_path("pair").value<std::string>()) {
            friend_.pair = *pair;
        }
        if (friend_.pair != "client" && friend_.pair != "server") {
            return std::unexpected(config_error{
                std::format("friends[{}].pair must be \"client\" or \"server\"", out.size())});
        }
        out.push_back(std::move(friend_));
    }
    for (std::size_t i = 0; i < out.size(); ++i) {
        for (std::size_t j = i + 1; j < out.size(); ++j) {
            if (out[i].domain == out[j].domain) {
                return std::unexpected(
                    config_error{std::format("friends domain {} listed twice", out[i].domain)});
            }
        }
    }
    return out;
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
        return std::unexpected(
            config_error{std::format("log.level must be one of: trace, debug, info, warn, error, "
                                     "critical")});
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
    if (cfg.server_tls && cfg.tls_cert.empty()) {
        return std::unexpected(config_error{"server.tls = true requires tls.cert and tls.key"});
    }
    if (cfg.min_password_len < 8 || cfg.min_password_len > 128) {
        return std::unexpected(config_error{"server.min_password_len must be 8..128"});
    }
    if (!cfg.server_domain.empty()) {
        const std::string& d = cfg.server_domain;
        const bool domain_ok = d.size() <= 253 && d.find("://") == std::string::npos &&
                               d.find('/') == std::string::npos &&
                               d.find(' ') == std::string::npos && d.front() != '.' &&
                               d.back() != '.';
        if (!domain_ok) {
            return std::unexpected(config_error{
                "server.domain must be a bare hostname or IP (no scheme, path, spaces)"});
        }
    }
    if (cfg.office_url.empty() && !cfg.office_wopi_url.empty()) {
        return std::unexpected(
            config_error{"office.wopi_url requires office.url (set both or neither)"});
    }
    if (cfg.office_proxy) {
        if (cfg.office_url.empty()) {
            return std::unexpected(config_error{"office.proxy requires office.url"});
        }
        if (!cfg.office_url.starts_with("http://")) {
            return std::unexpected(
                config_error{"office.proxy forwards to a plain-HTTP upstream; office.url must "
                             "start with http://"});
        }
    }
    return cfg;
}

} // namespace

std::expected<config, config_error> parse_config(const std::string_view toml_source) {
    toml::table tbl;
    try {
        tbl = toml::parse(std::string{toml_source}, nullptr);
    } catch (const toml::parse_error& err) {
        std::ostringstream where;
        where << err;
        return std::unexpected(config_error{std::format("config parse failed: {}", where.str())});
    }

    config cfg{};

    if (auto v = opt_string(tbl, "server.host"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        cfg.host = **v;
    }

    if (auto v = opt_int(tbl, "server.port"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        if (**v < 1 || **v > 65535) {
            return std::unexpected(config_error{"server.port must be between 1 and 65535"});
        }
        cfg.port = static_cast<std::uint16_t>(**v);
    }

    if (auto v = opt_int(tbl, "server.workers"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        if (**v < 0) {
            return std::unexpected(config_error{"server.workers must not be negative"});
        }
        cfg.workers = static_cast<unsigned>(**v);
    }

    if (auto v = opt_int(tbl, "server.health_port"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        if (**v < 0 || **v > 65535) {
            return std::unexpected(
                config_error{"server.health_port must be 0 (disabled) or between 1 and 65535"});
        }
        cfg.health_port = static_cast<std::uint16_t>(**v);
    }

    if (auto v = opt_bool(tbl, "server.tls"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        cfg.server_tls = **v;
    }

    if (auto v = opt_string(tbl, "server.domain"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        cfg.server_domain = **v;
    }
    if (auto v = opt_bool(tbl, "server.open_registration"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        cfg.open_registration = **v;
    }
    if (auto v = opt_int(tbl, "server.min_password_len"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        cfg.min_password_len = static_cast<unsigned>(**v);
    }

    if (auto v = parse_friends(tbl); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        cfg.friends = std::move(**v);
    }

    if (auto v = opt_string(tbl, "log.level"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        cfg.log_level = **v;
    }

    if (auto v = opt_bool(tbl, "log.json"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        cfg.json_logs = **v;
    }

    if (auto v = opt_string(tbl, "storage.root"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        cfg.storage_root = **v;
    }

    if (auto v = opt_int(tbl, "storage.zstd_level"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        if (**v < 1 || **v > 19) {
            return std::unexpected(config_error{"storage.zstd_level must be between 1 and 19"});
        }
        cfg.zstd_level = static_cast<int>(**v);
    }

    if (auto v = opt_bool(tbl, "storage.encryption"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        cfg.storage_encryption = **v;
    }

    std::optional<std::int64_t> chunk_min;
    std::optional<std::int64_t> chunk_avg;
    std::optional<std::int64_t> chunk_max;
    if (auto v = opt_int(tbl, "storage.chunk_min_kib"); !v) {
        return std::unexpected(v.error());
    } else {
        chunk_min = *v;
    }
    if (auto v = opt_int(tbl, "storage.chunk_avg_kib"); !v) {
        return std::unexpected(v.error());
    } else {
        chunk_avg = *v;
    }
    if (auto v = opt_int(tbl, "storage.chunk_max_kib"); !v) {
        return std::unexpected(v.error());
    } else {
        chunk_max = *v;
    }
    const std::int64_t lo = chunk_min.value_or(cfg.chunk_min_kib);
    const std::int64_t mid = chunk_avg.value_or(cfg.chunk_avg_kib);
    const std::int64_t hi = chunk_max.value_or(cfg.chunk_max_kib);
    if (lo < 64 || mid <= lo || hi <= mid || hi > 65536) {
        return std::unexpected(
            config_error{"storage chunk sizes must satisfy 64 <= min < avg < max <= 65536 KiB"});
    }
    cfg.chunk_min_kib = static_cast<unsigned>(lo);
    cfg.chunk_avg_kib = static_cast<unsigned>(mid);
    cfg.chunk_max_kib = static_cast<unsigned>(hi);

    if (auto v = opt_string(tbl, "db.dsn"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        cfg.db_dsn = **v;
    }

    if (auto v = opt_int(tbl, "db.pool_size"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        if (**v < 1 || **v > 64) {
            return std::unexpected(config_error{"db.pool_size must be between 1 and 64"});
        }
        cfg.db_pool_size = static_cast<unsigned>(**v);
    }

    if (auto v = opt_string(tbl, "tls.cert"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        cfg.tls_cert = **v;
    }

    if (auto v = opt_string(tbl, "tls.key"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        cfg.tls_key = **v;
    }

    if (auto v = opt_string(tbl, "web.root"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        cfg.web_root = **v;
    }

    if (auto v = opt_string(tbl, "office.url"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        cfg.office_url = **v;
    }

    if (auto v = opt_string(tbl, "office.wopi_url"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        cfg.office_wopi_url = **v;
    }

    if (auto v = opt_bool(tbl, "office.proxy"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        cfg.office_proxy = **v;
    }

    if (auto v = opt_string(tbl, "office.jwt_secret"); !v) {
        return std::unexpected(v.error());
    } else if (v->has_value()) {
        if ((*v)->size() < 16) {
            return std::unexpected(config_error{
                "office.jwt_secret must be at least 16 characters (or absent = editor JWT off)"});
        }
        cfg.office_jwt_secret = **v;
    }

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
