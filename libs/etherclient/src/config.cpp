#include <ether/client/config.hpp>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <system_error>

#include <toml++/toml.hpp>

#if !defined(_WIN32)
#include <pwd.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace ether::client {

namespace {

std::string toml_string(const std::string& value) {
    std::string out = "\"";
    for (const char c : value) {
        switch (c) {
        case '"':
            out += "\\\"";
            break;
        case '\\':
            out += "\\\\";
            break;
        case '\n':
            out += "\\n";
            break;
        case '\t':
            out += "\\t";
            break;
        default:
            out += c;
        }
    }
    out += '"';
    return out;
}

std::string opt_string_field(const toml::table& table, const char* key) {
    const auto node = table.at_path(key);
    const auto* value = node.as_string();
    return value != nullptr ? value->get() : std::string{};
}

std::optional<bool> opt_bool_field(const toml::table& table, const char* key) {
    const auto node = table.at_path(key);
    const auto* value = node.as_boolean();
    return value != nullptr ? std::optional<bool>{value->get()} : std::nullopt;
}

} // namespace

std::filesystem::path ctl_config_path() {
#if defined(_WIN32)
    if (const char* appdata = std::getenv("APPDATA"); appdata != nullptr && *appdata != '\0') {
        return std::filesystem::path{appdata} / "ether" / "ctl.toml";
    }
    return std::filesystem::path{"ctl.toml"};
#else
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg != nullptr && *xdg != '\0') {
        return std::filesystem::path{xdg} / "ether" / "ctl.toml";
    }
    std::filesystem::path home;
    if (const char* env = std::getenv("HOME"); env != nullptr && *env != '\0') {
        home = env;
    } else {
        passwd* pw = getpwuid(getuid());
        if (pw == nullptr || pw->pw_dir == nullptr) {
            return std::filesystem::path{"ctl.toml"};
        }
        home = pw->pw_dir;
    }
    return home / ".config" / "ether" / "ctl.toml";
#endif
}

ctl_config load_ctl_config(const std::filesystem::path& path) {
    ctl_config config;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        return config;
    }
    toml::table table;
    try {
        table = toml::parse_file(path.string());
    } catch (const toml::parse_error& err) {
        throw std::runtime_error("ctl.toml: " + std::string{err.description()});
    }
    config.host = opt_string_field(table, "host");
    config.port = opt_string_field(table, "port");
    config.plain = opt_bool_field(table, "plain");
    config.verify = opt_bool_field(table, "verify");
    config.pinned_cert = opt_string_field(table, "pinned_cert");
    config.token = opt_string_field(table, "token");
    return config;
}

void save_ctl_config(const std::filesystem::path& path, const ctl_config& config) {
    std::filesystem::create_directories(path.parent_path());

    std::string out = "# etherctl configuration — managed by `etherctl login`; host/port and\n"
                      "# pinned_cert are safe to hand-edit, token is a live server session.\n";
    if (!config.host.empty()) {
        out += "host = " + toml_string(config.host) + "\n";
    }
    if (!config.port.empty()) {
        out += "port = " + toml_string(config.port) + "\n";
    }
    if (config.plain.has_value()) {
        out += std::string{"plain = "} + (*config.plain ? "true" : "false") + "\n";
    }
    if (config.verify.has_value()) {
        out += std::string{"verify = "} + (*config.verify ? "true" : "false") + "\n";
    }
    if (!config.pinned_cert.empty()) {
        out += "pinned_cert = " + toml_string(config.pinned_cert) + "\n";
    }
    if (!config.token.empty()) {
        out += "token = " + toml_string(config.token) + "\n";
    }

    // tmp + rename so a crash mid-write cannot truncate the saved token.
    const std::filesystem::path tmp = path.string() + ".tmp";
    {
        std::ofstream file{tmp, std::ios::binary | std::ios::trunc};
        if (!file) {
            throw std::runtime_error("cannot write " + tmp.string());
        }
        file.write(out.data(), static_cast<std::streamsize>(out.size()));
        if (!file) {
            throw std::runtime_error("short write to " + tmp.string());
        }
    }
#if !defined(_WIN32)
    // The token is a bearer credential: never world-readable, even briefly.
    (void)::chmod(tmp.c_str(), 0600);
#endif
    std::filesystem::rename(tmp, path);
}

ctl_connection resolve_ctl(const ctl_config& file, const ctl_overrides& overrides) {
    ctl_connection conn;
    if (!file.host.empty()) {
        conn.host = file.host;
    }
    if (!file.port.empty()) {
        conn.port = file.port;
    }
    if (file.plain.has_value()) {
        conn.tls = !*file.plain;
    }
    if (file.verify.has_value()) {
        conn.verify = *file.verify;
    }
    conn.pinned_cert = file.pinned_cert;
    conn.token = file.token;

    if (!overrides.host.empty()) {
        conn.host = overrides.host;
    }
    if (!overrides.port.empty()) {
        conn.port = overrides.port;
    }
    if (overrides.plain.has_value()) {
        conn.tls = !*overrides.plain;
    }
    if (overrides.verify.has_value()) {
        conn.verify = *overrides.verify;
    }
    if (!overrides.pinned_cert.empty()) {
        conn.pinned_cert = overrides.pinned_cert;
    }
    if (!overrides.token.empty()) {
        conn.token = overrides.token;
    }
    return conn;
}

} // namespace ether::client
