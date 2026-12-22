#pragma once

// etherctl's persisted connection settings (~/.config/ether/ctl.toml). The
// file is machine-managed by `etherctl login`/`logout` (token + TOFU pin);
// host/port are safe to hand-edit. Precedence everywhere: explicit command
// flags > environment > this file > built-in defaults.

#include <filesystem>
#include <optional>
#include <string>

namespace ether::client {

// Values read from ctl.toml; empty/nullopt means "not set in the file".
struct ctl_config {
    std::string host;
    std::string port;
    std::optional<bool> plain;
    std::optional<bool> verify;
    std::string pinned_cert;
    std::string token;
};

// $XDG_CONFIG_HOME/ether/ctl.toml, else ~/.config/ether/ctl.toml;
// on Windows %APPDATA%/ether/ctl.toml.
std::filesystem::path ctl_config_path();

// A missing file is not an error — returns an all-unset config. A malformed
// file throws std::runtime_error with the parser's message.
ctl_config load_ctl_config(const std::filesystem::path& path);

// Full rewrite (parent dirs created; tmp + rename; 0600 on POSIX). Unknown
// keys and hand-written comments do not survive a save — the file is owned
// by etherctl.
void save_ctl_config(const std::filesystem::path& path, const ctl_config& config);

// Effective connection settings with the documented precedence.
struct ctl_connection {
    std::string host = "127.0.0.1";
    std::string port = "443";
    bool tls = true;
    bool verify = false;
    std::string pinned_cert;
    std::string token;
};

// Explicit values from flags/environment; empty or unset means "not given".
struct ctl_overrides {
    std::string host;
    std::string port;
    std::optional<bool> plain;
    std::optional<bool> verify;
    std::string pinned_cert;
    std::string token;
};

ctl_connection resolve_ctl(const ctl_config& file, const ctl_overrides& overrides);

} // namespace ether::client
