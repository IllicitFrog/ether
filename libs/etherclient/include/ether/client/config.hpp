#pragma once

// etherctl's persisted settings (~/.config/ether/ctl.toml). The token and
// TOFU pin are machine-managed by `etherctl login`/`logout`; host/port and
// username/password are hand-edited (saves never clear the credentials).
// Saves rewrite only the known connection keys — anything else in the file
// ([[sync]] pairs, hand-written comments) survives. Precedence everywhere:
// explicit command flags > environment > this file > built-in defaults.

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace ether::client {

// Values read from ctl.toml; empty/nullopt means "not set in the file".
// username/password are a hand-edited alternative to a saved token: tools
// that run rarely (a nightly timer) authenticate per invocation instead of
// holding a session. Saves never clear them — removing them is a hand edit.
struct ctl_config {
    std::string host;
    std::string port;
    std::optional<bool> plain;
    std::optional<bool> verify;
    std::string pinned_cert;
    std::string token;
    std::string username;
    std::string password;
};

// $XDG_CONFIG_HOME/ether/ctl.toml, else ~/.config/ether/ctl.toml;
// on Windows %APPDATA%/ether/ctl.toml.
std::filesystem::path ctl_config_path();

// A missing file is not an error — returns an all-unset config. A malformed
// file throws std::runtime_error with the parser's message.
ctl_config load_ctl_config(const std::filesystem::path& path);

// Rewrite of the connection keys (parent dirs created; tmp + rename; 0600 on
// POSIX). Everything else in the file — [[sync]] pairs, comments, unknown
// keys — is preserved through the rewrite.
void save_ctl_config(const std::filesystem::path& path, const ctl_config& config);

// One configured folder binding: a [[sync]] entry in ctl.toml.
struct sync_pair {
    std::string space;     // space name, resolved at run time
    std::string path;      // absolute local folder
    std::string direction; // "" | "both" | "push" | "pull" (empty = both)
};

// Malformed pairs (missing space/path, unknown direction) throw rather than
// being skipped — a typo in a timer-driven config must fail loudly.
std::vector<sync_pair> load_sync_pairs(const std::filesystem::path& path);

// Rewrites only the [[sync]] array; connection keys and comments survive.
void save_sync_pairs(const std::filesystem::path& path, const std::vector<sync_pair>& pairs);

// Effective connection settings with the documented precedence.
struct ctl_connection {
    std::string host = "127.0.0.1";
    std::string port = "443";
    bool tls = true;
    bool verify = false;
    std::string pinned_cert;
    std::string token;
    std::string username;
    std::string password;
};

// Explicit values from flags/environment; empty or unset means "not given".
struct ctl_overrides {
    std::string host;
    std::string port;
    std::optional<bool> plain;
    std::optional<bool> verify;
    std::string token;
    std::string username;
    std::string password;
};

ctl_connection resolve_ctl(const ctl_config& file, const ctl_overrides& overrides);

} // namespace ether::client
