#include <ether/client/config.hpp>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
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

// Parses the file if present; a malformed file is a loud failure everywhere
// (config errors must not be swallowed by whichever command tripped on it).
bool parse_ctl_file(const std::filesystem::path& path, toml::table& table) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec) || ec) {
        return false;
    }
    try {
        table = toml::parse_file(path.string());
    } catch (const toml::parse_error& err) {
        throw std::runtime_error("ctl.toml: " + std::string{err.description()});
    }
    return true;
}

// Connection keys are set-or-cleared by every save; anything else in the
// table ([[sync] pairs, comments, unknown keys) rides through untouched.
void set_string(toml::table& table, const char* key, const std::string& value) {
    if (value.empty()) {
        table.erase(key);
    } else {
        table.insert_or_assign(key, value);
    }
}

void set_bool(toml::table& table, const char* key, const std::optional<bool>& value) {
    if (!value.has_value()) {
        table.erase(key);
    } else {
        table.insert_or_assign(key, *value);
    }
}

// tmp + rename so a crash mid-write cannot truncate the saved token; the
// token is a bearer credential, so the file is never world-readable.
void write_ctl_file(const std::filesystem::path& path, const std::string& content) {
    std::filesystem::create_directories(path.parent_path());
    const std::filesystem::path tmp = path.string() + ".tmp";
    {
        std::ofstream file{tmp, std::ios::binary | std::ios::trunc};
        if (!file) {
            throw std::runtime_error("cannot write " + tmp.string());
        }
        file.write(content.data(), static_cast<std::streamsize>(content.size()));
        if (!file) {
            throw std::runtime_error("short write to " + tmp.string());
        }
    }
#if !defined(_WIN32)
    (void)::chmod(tmp.c_str(), 0600);
#endif
    std::filesystem::rename(tmp, path);
}

bool is_sync_direction(const std::string& direction) {
    return direction.empty() || direction == "both" || direction == "push" || direction == "pull";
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
    toml::table table;
    parse_ctl_file(path, table);
    config.host = opt_string_field(table, "host");
    config.port = opt_string_field(table, "port");
    config.plain = opt_bool_field(table, "plain");
    config.verify = opt_bool_field(table, "verify");
    config.pinned_cert = opt_string_field(table, "pinned_cert");
    config.token = opt_string_field(table, "token");
    config.username = opt_string_field(table, "username");
    config.password = opt_string_field(table, "password");
    return config;
}

void save_ctl_config(const std::filesystem::path& path, const ctl_config& config) {
    toml::table table;
    const bool had_existing = parse_ctl_file(path, table);
    set_string(table, "host", config.host);
    set_string(table, "port", config.port);
    set_bool(table, "plain", config.plain);
    set_bool(table, "verify", config.verify);
    set_string(table, "pinned_cert", config.pinned_cert);
    set_string(table, "token", config.token);
    if (!config.username.empty()) {
        set_string(table, "username", config.username);
    }
    if (!config.password.empty()) {
        set_string(table, "password", config.password);
    }

    std::ostringstream out;
    if (!had_existing) {
        out << "# etherctl configuration — managed by `etherctl login`; host/port and\n"
               "# pinned_cert are safe to hand-edit, token is a live server session.\n";
    }
    // The TOML writer normalizes formatting and does not carry comments —
    // values (including hand-written [[sync]] pairs) survive.
    out << toml::toml_formatter{table};
    write_ctl_file(path, out.str());
}

std::vector<sync_pair> load_sync_pairs(const std::filesystem::path& path) {
    std::vector<sync_pair> pairs;
    toml::table table;
    parse_ctl_file(path, table);
    const toml::array* entries = table.get_as<toml::array>("sync");
    if (entries == nullptr) {
        return pairs;
    }
    for (std::size_t i = 0; i < entries->size(); ++i) {
        const toml::table* entry = (*entries)[i].as_table();
        if (entry == nullptr) {
            throw std::runtime_error("ctl.toml: sync entry #" + std::to_string(i + 1) +
                                     " is not a [[sync]] table");
        }
        sync_pair pair;
        pair.space = opt_string_field(*entry, "space");
        pair.path = opt_string_field(*entry, "path");
        pair.direction = opt_string_field(*entry, "direction");
        if (pair.space.empty() || pair.path.empty()) {
            throw std::runtime_error("ctl.toml: sync entry #" + std::to_string(i + 1) +
                                     " needs both space and path");
        }
        if (!is_sync_direction(pair.direction)) {
            throw std::runtime_error("ctl.toml: sync entry #" + std::to_string(i + 1) +
                                     " has an unknown direction '" + pair.direction +
                                     "' (both, push or pull)");
        }
        pairs.push_back(std::move(pair));
    }
    return pairs;
}

void save_sync_pairs(const std::filesystem::path& path, const std::vector<sync_pair>& pairs) {
    toml::table table;
    parse_ctl_file(path, table);
    table.erase("sync");
    toml::array entries;
    for (const auto& pair : pairs) {
        if (!is_sync_direction(pair.direction)) {
            throw std::runtime_error("unknown sync direction '" + pair.direction +
                                     "' (both, push or pull)");
        }
        toml::table entry;
        entry.insert("space", pair.space);
        entry.insert("path", pair.path);
        if (!pair.direction.empty()) {
            entry.insert("direction", pair.direction);
        }
        entries.push_back(std::move(entry));
    }
    table.insert_or_assign("sync", std::move(entries));

    std::ostringstream out;
    out << toml::toml_formatter{table};
    write_ctl_file(path, out.str());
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
    conn.username = file.username;
    conn.password = file.password;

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
    if (!overrides.token.empty()) {
        conn.token = overrides.token;
    }
    if (!overrides.username.empty()) {
        conn.username = overrides.username;
    }
    if (!overrides.password.empty()) {
        conn.password = overrides.password;
    }
    return conn;
}

} // namespace ether::client
