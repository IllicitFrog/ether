#pragma once

#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace ether::core {

// A paired etherd instance (`[[friends]]`). Parsed and validated today;
// federation traffic comes later. `pair` is who initiates the connection:
// "client" dials out (for boxes behind firewalls), "server" listens.
struct friend_server {
    std::string domain;
    std::string keys;           // key material location; empty = default
    std::string pair{"client"}; // "client" or "server"
};

// Runtime configuration, loaded from a TOML file (`ether.toml`).
// Absent fields keep their defaults; bad configs fail fast.
struct config {
    // [server]
    std::string host{"127.0.0.1"};
    std::uint16_t port{8443};
    unsigned workers{0}; // 0 = one worker per hardware thread
    // [server] explicit TLS request; true without cert/key fails validation
    bool server_tls{false};
    // [server] this instance's federated domain (hostname or IP). Empty =
    // local-only instance; users render as name@domain once set.
    std::string server_domain;
    // [server] closed signups: POST /api/v1/auth/register returns 403 when
    // false (the admin console creates users instead).
    bool open_registration{true};
    // [server] minimum accepted password length for new passwords
    // (8..128). Existing passwords are unaffected — only new sets.
    unsigned min_password_len{10};

    // [[friends]] paired instances (validated, not yet acted upon)
    std::vector<friend_server> friends;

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

    // [office] external WOPI editor service (OnlyOffice/Collabora). Both
    // empty = in-browser editing disabled (office spaces still list and
    // download documents). `url` is where browsers reach the editor;
    // `wopi_url` is where the editor reaches etherd's /wopi endpoints.
    std::string office_url;
    std::string office_wopi_url;
    // [office] JWT secret shared with the editor service; empty = the editor
    // runs with JWT checks disabled (current default)
    std::string office_jwt_secret;
    // [office] serve the editor same-origin under this server's listener at
    // /office/ by reverse-proxying office.url (a plain-HTTP upstream) —
    // TLS-fronts it with zero external moving parts
    bool office_proxy{false};
};

struct config_error {
    std::string message;
};

// Parse TOML configuration text. Absent fields keep their defaults;
// syntax errors, wrong-typed fields and out-of-range values are errors.
[[nodiscard]] std::expected<config, config_error> parse_config(std::string_view toml_source);

// Read and parse a configuration file.
[[nodiscard]] std::expected<config, config_error> load_config(const std::filesystem::path& path);

} // namespace ether::core
