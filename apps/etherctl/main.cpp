// etherctl — headless CLI for a running etherd instance.
//
//   etherctl [--config F] [--host H] [--port P] [--plain] [--verify]
//            [--token T | --username U --password P] CMD ...
//
// User commands (any account):
//   login [USERNAME] [--password P]  authenticate; save the session token to
//                                    ctl.toml (0600) with the server cert pin
//   logout                           end the session on the server and locally
//   vault list [--folder NAME]       entry titles/usernames, decrypted locally
//   vault get <ID|TITLE> [--username|--url|--notes|--secret] [-c|--clip]
//            [--clear N]             print one entry; -c puts the secret on
//                                    the clipboard (auto-clears after N s, 20)
//
// Admin commands (admin role):
//   health                           authed round trip (GET /api/v1/admin/ping;
//                                    the /healthz route lives on the ops port)
//   stats                            local users/spaces/nodes/chunks/storage
//   users [list]                     list local users (role, state, quota, usage)
//   users create U P [--role admin|user] [--quota BYTES] [--email E]
//   users patch ID [--role R] [--disable|--enable] [--quota BYTES]
//   gc                               retention purge + chunk GC
//   settings [get | grace N | user-grace N | trash N | registration public|approval]
//   audit [--limit N]                tail the audit log (newest first)
//
// Connection settings resolve as flags > environment > ctl.toml > defaults
// (127.0.0.1:443 over TLS, self-signed certificates accepted). Vault master
// passwords are prompted (echo off); scripts can pipe one via stdin or set
// ETHER_VAULT_PASSWORD. The master password never reaches the server.

#include <algorithm>
#include <boost/json.hpp>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <map>
#include <string>
#include <vector>

#include <ether/client/api.hpp>
#include <ether/client/config.hpp>
#include <ether/client/vault_crypto.hpp>

#if defined(_WIN32)
#include <conio.h>
#else
#include <termios.h>
#include <unistd.h>
#endif

namespace {

namespace json = boost::json;
using ether::client::api_client;
using ether::client::client_error;
using ether::client::ctl_config;
using ether::client::ctl_connection;
using ether::client::ctl_overrides;

// Strict base-10 integer parse: stoll happily accepts "10GB" as 10 and
// "1e9" as 1, silently sending the wrong number to the server. Usage errors
// exit 2 like every other malformed invocation.
long long parse_int(const std::string& text) {
    if (text.empty() || !std::all_of(text.begin(), text.end(),
                                     [](unsigned char c) { return c >= '0' && c <= '9'; })) {
        std::cerr << "etherctl: '" << text << "' is not a whole number\n";
        std::exit(2);
    }
    try {
        return std::stoll(text);
    } catch (const std::exception&) {
        std::cerr << "etherctl: '" << text << "' is out of range\n";
        std::exit(2);
    }
}

// ---- prompts -----------------------------------------------------------------

std::string prompt_line(const std::string& label) {
    std::fputs(label.c_str(), stderr);
    std::fflush(stderr);
    std::string line;
    if (!std::getline(std::cin, line)) {
        std::cerr << "etherctl: no input on stdin\n";
        std::exit(2);
    }
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
        line.pop_back();
    }
    return line;
}

#if defined(_WIN32)

std::string prompt_password(const std::string& label) {
    std::fputs(label.c_str(), stderr);
    std::fflush(stderr);
    std::string line;
    for (;;) {
        const int c = _getch();
        if (c == '\r' || c == '\n') {
            break;
        }
        if (c == '\b' || c == 127) {
            if (!line.empty()) {
                line.pop_back();
            }
            continue;
        }
        if (c == 3) { // ctrl-c
            std::exit(130);
        }
        line.push_back(static_cast<char>(c));
    }
    std::fputc('\n', stderr);
    return line;
}

#else

// sudo-style echo-off prompt; piped stdin reads plain lines so scripts can
// feed a password without touching a terminal.
std::string prompt_password(const std::string& label) {
    std::fputs(label.c_str(), stderr);
    std::fflush(stderr);
    if (!isatty(STDIN_FILENO)) {
        std::string line;
        if (!std::getline(std::cin, line)) {
            std::cerr << "etherctl: no input on stdin\n";
            std::exit(2);
        }
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
            line.pop_back();
        }
        return line;
    }
    termios saved{};
    if (tcgetattr(STDIN_FILENO, &saved) != 0) {
        std::cerr << "etherctl: cannot read terminal settings\n";
        std::exit(2);
    }
    termios hidden = saved;
    hidden.c_lflag &= static_cast<tcflag_t>(~ECHO);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &hidden);
    std::string line;
    const bool ok = static_cast<bool>(std::getline(std::cin, line));
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved);
    std::fputc('\n', stderr);
    if (!ok) {
        std::cerr << "etherctl: no input on stdin\n";
        std::exit(2);
    }
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
        line.pop_back();
    }
    return line;
}

#endif

// The vault master password: never a command-line flag (history + ps leak).
// Prompted on a terminal; scripts pipe it via stdin or set the env var.
std::string vault_password() {
    if (const char* env = std::getenv("ETHER_VAULT_PASSWORD"); env != nullptr && *env != '\0') {
        return env;
    }
    return prompt_password("Vault master password: ");
}

// ---- clipboard -----------------------------------------------------------------

#if defined(_WIN32)

void copy_to_clipboard(const std::string& text, int clear_seconds) {
    std::string cmd = "powershell -NoProfile -command Set-Clipboard -Value '";
    for (const char c : text) {
        cmd += c == '\'' ? "''" : std::string{c};
    }
    cmd += "'";
    if (std::system(cmd.c_str()) != 0) {
        std::cerr << "etherctl: clipboard copy failed\n";
        std::exit(1);
    }
    (void)clear_seconds; // no auto-clear on this build
}

#else

const char* clipboard_set_command() {
    if (std::getenv("WAYLAND_DISPLAY") != nullptr) {
        return "wl-copy";
    }
    if (std::getenv("DISPLAY") != nullptr) {
        return "xclip -selection clipboard";
    }
    std::cerr << "etherctl: no clipboard available (need wl-copy or xclip)\n";
    std::exit(1);
}

void clipboard_write(const char* set_command, const std::string& text) {
    FILE* proc = popen(set_command, "w");
    if (proc == nullptr) {
        std::cerr << "etherctl: clipboard copy failed\n";
        std::exit(1);
    }
    std::fwrite(text.data(), 1, text.size(), proc);
    if (pclose(proc) != 0) {
        std::cerr << "etherctl: clipboard copy failed (is the tool installed?)\n";
        std::exit(1);
    }
}

void copy_to_clipboard(const std::string& text, int clear_seconds) {
    const char* set_command = clipboard_set_command();
    clipboard_write(set_command, text);
    if (clear_seconds <= 0) {
        return;
    }
    // Detached child replaces the clipboard after the grace period; the CLI
    // exits immediately, the orphan reaps itself via init.
    const pid_t pid = fork();
    if (pid == 0) {
        setsid();
        sleep(static_cast<unsigned>(clear_seconds));
        clipboard_write(set_command, "");
        _exit(0);
    }
}

#endif

// ---- shared output helpers ------------------------------------------------------

void usage() {
    std::cerr
        << "usage: etherctl [--config F] [--host H] [--port P] [--plain] [--verify] "
           "[--token T | --username U --password P] CMD ...\n"
           "  user: login [U] [--password P] | logout | vault list [--folder NAME]\n"
           "        vault get <ID|TITLE> [--username|--url|--notes|--secret] [-c] [--clear N]\n"
           "  admin: health | stats | users [list|create|patch] | gc | audit [--limit N]\n"
           "         settings [get | grace N | user-grace N | trash N | registration "
           "public|approval]\n";
}

std::string pretty(const std::string& raw) {
    const json::value parsed = json::parse(raw);
    json::array arr;
    if (parsed.is_array()) {
        for (const auto& item : parsed.as_array()) {
            arr.push_back(item);
        }
    } else {
        arr.push_back(parsed);
    }
    return json::serialize(arr);
}

std::string human_bytes(std::int64_t n) {
    constexpr const char* kUnits[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = static_cast<double>(n);
    int unit = 0;
    while (v >= 1024.0 && unit < 4) {
        v /= 1024.0;
        ++unit;
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.1f %s", v, kUnits[unit]);
    return buf;
}

// Walks `args` from `begin` into `body`. Value flags consume two entries,
// bare flags one; anything unknown or truncated is a usage error. The old
// strict pair-walk silently dropped trailing bare flags (`--disable` alone
// no-oped; `--disable --quota N` lost the quota).
int collect_flags(const std::vector<std::string>& args, std::size_t begin, json::object& body) {
    for (std::size_t i = begin; i < args.size();) {
        const std::string& flag = args[i];
        if (flag == "--role" && i + 1 < args.size()) {
            body["role"] = args[i + 1];
            i += 2;
        } else if (flag == "--quota" && i + 1 < args.size()) {
            body["quota_bytes"] = parse_int(args[i + 1]);
            i += 2;
        } else if (flag == "--email" && i + 1 < args.size()) {
            body["email"] = args[i + 1];
            i += 2;
        } else if (flag == "--disable") {
            body["disabled"] = true;
            i += 1;
        } else if (flag == "--enable") {
            body["disabled"] = false;
            i += 1;
        } else {
            std::cerr << "etherctl: unknown or truncated flag '" << flag << "'\n";
            return 2;
        }
    }
    return 0;
}

int cmd_stats(api_client& api) {
    const json::object stats = json::parse(api.admin_get("/api/v1/admin/stats")).as_object();
    std::cout << "users (local):    " << stats.at("users") << "\n"
              << "spaces:           " << stats.at("spaces") << "\n"
              << "nodes (live):     " << stats.at("nodes") << "\n"
              << "chunks:           " << stats.at("chunks") << "\n"
              << "storage:          " << human_bytes(stats.at("storage_bytes").as_int64()) << "\n";
    return 0;
}

int cmd_users_list(api_client& api) {
    const json::array users = json::parse(api.admin_get("/api/v1/admin/users")).as_array();
    for (const auto& value : users) {
        const auto& u = value.as_object();
        std::cout << u.at("id").as_string() << "  " << u.at("username").as_string() << "  ["
                  << u.at("role").as_string() << "]";
        if (u.at("disabled").as_bool()) {
            std::cout << "  DISABLED";
        }
        if (!u.at("approved").as_bool()) {
            std::cout << "  PENDING";
        }
        if (!u.at("deleted_at").is_null()) {
            std::cout << "  DELETED";
            if (const auto* days = u.if_contains("days_left");
                days != nullptr && days->is_int64()) {
                std::cout << " (" << days->as_int64() << "d left)";
            }
        }
        std::cout << "  quota " << human_bytes(u.at("quota_bytes").as_int64()) << "  used "
                  << human_bytes(u.at("used_bytes").as_int64()) << "\n";
    }
    return 0;
}

int cmd_audit(api_client& api, std::int64_t limit) {
    std::string body = api.admin_get("/api/v1/admin/audit?limit=" + std::to_string(limit));
    const json::array rows = json::parse(body).as_array();
    for (const auto& value : rows) {
        const auto& r = value.as_object();
        std::cout << r.at("id") << "  " << r.at("created_at").as_string() << "  "
                  << r.at("actor").as_string() << "  " << r.at("action").as_string();
        const auto& target = r.at("target").as_string();
        if (!target.empty()) {
            std::cout << "  " << target;
        }
        const auto& detail = r.at("detail");
        if (!detail.as_object().empty()) {
            std::cout << "  " << json::serialize(detail);
        }
        std::cout << "\n";
    }
    return 0;
}

// ---- vault -----------------------------------------------------------------

// One decrypted item row plus its (possibly null) folder id.
struct vault_item {
    std::string id;
    std::string folder_id; // '' = unfiled
    ether::client::vault_entry entry;
};

// Unlocked vault: derived key, decrypted folder names and entries. The key
// lives only in this struct and dies with it.
struct unlocked_vault {
    std::vector<std::byte> key;
    std::map<std::string, std::string> folder_names; // folder id -> decrypted name
    std::vector<vault_item> items;
};

unlocked_vault unlock_vault(api_client& api) {
    json::object meta;
    try {
        meta = json::parse(api.admin_get("/api/v1/vault")).as_object();
    } catch (const client_error& err) {
        if (err.status() == 404) {
            std::cerr << "etherctl: no vault on this account (create one in the web UI)\n";
            std::exit(1);
        }
        throw;
    }
    const auto text = [&meta](const char* field) -> std::string {
        const auto* value = meta.if_contains(field);
        return value != nullptr && value->is_string() ? std::string{value->get_string()}
                                                      : std::string{};
    };
    const auto* iterations = meta.if_contains("iterations");
    const auto key = ether::client::derive_vault_key(
        vault_password(), text("salt"),
        iterations != nullptr && iterations->is_int64() ? iterations->as_int64() : 600000);
    if (!ether::client::verify_vault_key(key, text("check_blob"))) {
        std::cerr << "etherctl: wrong vault master password\n";
        std::exit(1);
    }

    unlocked_vault vault;
    vault.key = key;
    const json::array folders = json::parse(api.admin_get("/api/v1/vault/folders")).as_array();
    for (const auto& value : folders) {
        const auto& row = value.as_object();
        try {
            vault.folder_names.insert_or_assign(
                std::string{row.at("id").as_string()},
                ether::client::open_sealed_text(key, row.at("name_blob").as_string(),
                                                row.at("name_iv").as_string()));
        } catch (const std::exception&) {
            vault.folder_names.insert_or_assign(std::string{row.at("id").as_string()},
                                                "⚠ unreadable folder");
        }
    }
    const json::array rows = json::parse(api.admin_get("/api/v1/vault/items")).as_array();
    for (const auto& value : rows) {
        const auto& row = value.as_object();
        vault_item item;
        item.id = std::string{row.at("id").as_string()};
        const auto* folder = row.if_contains("folder_id");
        item.folder_id =
            folder != nullptr && folder->is_string() ? std::string{folder->get_string()} : "";
        try {
            item.entry = ether::client::open_vault_entry(key, row.at("blob").as_string(),
                                                         row.at("iv").as_string());
        } catch (const std::exception& err) {
            std::cerr << "etherctl: entry " << item.id << " is unreadable: " << err.what() << "\n";
            std::exit(1);
        }
        vault.items.push_back(std::move(item));
    }
    return vault;
}

int cmd_vault_list(api_client& api, const std::string& folder_filter) {
    const unlocked_vault vault = unlock_vault(api);
    std::string folder_id; // '' = no filter
    if (!folder_filter.empty()) {
        for (const auto& [id, name] : vault.folder_names) {
            if (name == folder_filter) {
                folder_id = id;
                break;
            }
        }
        if (folder_id.empty()) {
            std::cerr << "etherctl: no folder named '" << folder_filter << "'\n";
            return 1;
        }
    }
    for (const auto& item : vault.items) {
        if (!folder_id.empty() && item.folder_id != folder_id) {
            continue;
        }
        std::cout << item.id << "  ";
        if (folder_id.empty()) {
            if (const auto it = vault.folder_names.find(item.folder_id);
                it != vault.folder_names.end()) {
                std::cout << '[' << it->second << "]  ";
            }
        }
        std::cout << item.entry.title;
        if (!item.entry.username.empty()) {
            std::cout << "  " << item.entry.username;
        }
        std::cout << "\n";
    }
    return 0;
}

int cmd_vault_get(api_client& api, const std::string& ref, const std::vector<std::string>& args) {
    // At most one field selector; -c/--clip is separate (always the secret).
    std::string_view field;
    bool clip = false;
    int clear_seconds = 20;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& flag = args[i];
        if (flag == "--username") {
            field = "username";
        } else if (flag == "--url") {
            field = "url";
        } else if (flag == "--notes") {
            field = "notes";
        } else if (flag == "--secret") {
            field = "secret";
        } else if (flag == "-c" || flag == "--clip") {
            clip = true;
        } else if (flag == "--clear" && i + 1 < args.size()) {
            clear_seconds = static_cast<int>(parse_int(args[++i]));
        } else {
            std::cerr << "etherctl: unknown or truncated flag '" << flag << "'\n";
            return 2;
        }
    }
    if (!field.empty() && clip) {
        std::cerr << "etherctl: --clip already carries the secret; drop the field flag\n";
        return 2;
    }

    const unlocked_vault vault = unlock_vault(api);
    const vault_item* picked = nullptr;
    for (const auto& item : vault.items) {
        if (item.id == ref) {
            picked = &item;
            break;
        }
    }
    if (picked == nullptr) {
        const vault_item* case_folded = nullptr;
        int exact = 0;
        for (const auto& item : vault.items) {
            if (item.entry.title == ref) {
                picked = &item;
                exact += 1;
            } else if (case_folded == nullptr &&
                       std::equal(ref.begin(), ref.end(), item.entry.title.begin(),
                                  item.entry.title.end(), [](char a, char b) {
                                      return std::tolower(static_cast<unsigned char>(a)) ==
                                             std::tolower(static_cast<unsigned char>(b));
                                  })) {
                case_folded = &item;
            }
        }
        if (exact > 1) {
            std::cerr << "etherctl: '" << ref << "' matches several entries — use an id\n";
            for (const auto& item : vault.items) {
                if (item.entry.title == ref) {
                    std::cerr << "  " << item.id << "  " << item.entry.title << "\n";
                }
            }
            return 1;
        }
        if (picked == nullptr) {
            picked = case_folded;
        }
    }
    if (picked == nullptr) {
        std::cerr << "etherctl: no entry '" << ref << "'\n";
        return 1;
    }

    if (clip) {
        copy_to_clipboard(picked->entry.secret, clear_seconds);
        std::cout << "copied — clears in " << clear_seconds << "s\n";
        return 0;
    }
    if (!field.empty()) {
        const std::string& value = field == "username" ? picked->entry.username
                                   : field == "url"    ? picked->entry.url
                                   : field == "notes"  ? picked->entry.notes
                                                       : picked->entry.secret;
        std::cout << value << "\n";
        return 0;
    }
#if !defined(_WIN32)
    if (isatty(STDOUT_FILENO) != 0) {
        std::cerr << "(secret printed to the terminal)\n";
    }
#endif
    std::cout << "title:    " << picked->entry.title << "\n"
              << "url:      " << picked->entry.url << "\n"
              << "username: " << picked->entry.username << "\n"
              << "secret:   " << picked->entry.secret << "\n"
              << "notes:    " << picked->entry.notes << "\n";
    return 0;
}

// ---- login / logout -----------------------------------------------------------

int cmd_login(api_client& api, const ctl_config& file, const ctl_connection& conn,
              const std::filesystem::path& config_path, const std::vector<std::string>& args) {
    std::string username;
    std::string password;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (args[i] == "--password" && i + 1 < args.size()) {
            password = args[++i];
        } else if (!args[i].starts_with("--")) {
            username = args[i];
        } else {
            std::cerr << "etherctl: unknown or truncated flag '" << args[i] << "'\n";
            return 2;
        }
    }
    if (username.empty()) {
        username = prompt_line("Username: ");
    }
    if (password.empty()) {
        password = prompt_password("Password: ");
    }
    try {
        api.login(username, password);
    } catch (const std::exception& err) {
        std::cerr << "etherctl: login failed: " << err.what() << "\n";
        return 1;
    }

    // Persist the resolved connection profile, not just the token: a login
    // made with --host must be reusable without the flag next time. Trust on
    // first use: pin the certificate the server just presented (TLS only).
    ctl_config updated;
    updated.host = conn.host;
    updated.port = conn.port;
    updated.plain = !conn.tls;
    updated.verify = conn.verify;
    updated.token = api.token();
    if (conn.tls && file.pinned_cert.empty()) {
        const std::string& fingerprint = api.fingerprint();
        if (!fingerprint.empty()) {
            updated.pinned_cert = fingerprint;
            std::cout << "pinned server certificate " << fingerprint << "\n";
        } else {
            updated.pinned_cert = file.pinned_cert;
        }
    } else {
        updated.pinned_cert = file.pinned_cert;
    }
    ether::client::save_ctl_config(config_path, updated);
    std::cout << "logged in as " << username << "; session saved to " << config_path << "\n";
    return 0;
}

int cmd_logout(api_client& api, const ctl_connection& conn,
               const std::filesystem::path& config_path) {
    if (conn.token.empty()) {
        std::cerr << "etherctl: not logged in\n";
        return 1;
    }
    try {
        api.logout();
    } catch (const std::exception& err) {
        // The session may already be gone (expiry, server restart): dropping
        // the local token is still the right outcome.
        std::cerr << "etherctl: server logout skipped (" << err.what() << ")\n";
    }
    ctl_config updated = ether::client::load_ctl_config(config_path);
    updated.token.clear();
    ether::client::save_ctl_config(config_path, updated);
    std::cout << "logged out; session removed from " << config_path << "\n";
    return 0;
}

// ---- dispatch -----------------------------------------------------------------

int run(int argc, char** argv) {
    ether::client::ctl_overrides overrides;
    std::filesystem::path config_path = ether::client::ctl_config_path();
    std::vector<std::string> args;
    std::string flag_username;
    std::string flag_password;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--host" && i + 1 < argc) {
            overrides.host = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            overrides.port = argv[++i];
        } else if (arg == "--token" && i + 1 < argc) {
            overrides.token = argv[++i];
        } else if (arg == "--username" && i + 1 < argc) {
            flag_username = argv[++i];
        } else if (arg == "--password" && i + 1 < argc) {
            flag_password = argv[++i];
        } else if (arg == "--config" && i + 1 < argc) {
            config_path = argv[++i];
        } else if (arg == "--plain") {
            overrides.plain = true;
        } else if (arg == "--verify") {
            overrides.verify = true;
        } else {
            args.push_back(arg);
        }
    }
    if (args.empty()) {
        usage();
        return 2;
    }
    const ctl_config file = ether::client::load_ctl_config(config_path);
    ctl_overrides with_env = overrides;
    if (with_env.token.empty()) {
        if (const char* env = std::getenv("ETHER_TOKEN"); env != nullptr && *env != '\0') {
            with_env.token = env;
        }
    }
    const ctl_connection conn = ether::client::resolve_ctl(file, with_env);
    api_client api{conn.host, conn.port, conn.tls, conn.verify};
    if (!conn.pinned_cert.empty()) {
        api.set_pinned_cert(conn.pinned_cert);
    }

    const std::string& cmd = args[0];

    // login/logout manage credentials themselves; everything else needs auth.
    if (cmd == "login") {
        return cmd_login(api, file, conn, config_path,
                         std::vector<std::string>(args.begin() + 1, args.end()));
    }
    if (cmd == "logout") {
        return cmd_logout(api, conn, config_path);
    }

    // Account auth: explicit flags beat the resolved token; a --username
    // without a password prompts (echo off) so history stays clean.
    try {
        if (!conn.token.empty()) {
            api.set_token(conn.token);
        } else if (!flag_username.empty()) {
            const std::string password =
                !flag_password.empty() ? flag_password : prompt_password("Password: ");
            api.login(flag_username, password);
        } else {
            std::cerr << "etherctl: no credentials — run `etherctl login` or pass --token\n";
            return 1;
        }
    } catch (const std::exception& err) {
        std::cerr << "etherctl: auth failed: " << err.what() << "\n";
        return 1;
    }

    if (cmd == "health") {
        // A real round trip, not a local echo: the authed admin ping rides
        // the API listener and resolves the session against the database.
        // (/healthz lives on the ops port, which this CLI does not target.)
        const auto pong = json::parse(api.admin_get("/api/v1/admin/ping")).as_object();
        std::cout << "ok (server at " << conn.host << ':' << conn.port << ", admin "
                  << pong.at("user").as_string() << ")\n";
        return 0;
    }
    if (cmd == "vault" && args.size() >= 2 && args[1] == "list") {
        std::string folder;
        for (std::size_t i = 2; i + 1 < args.size(); i += 2) {
            if (args[i] == "--folder") {
                folder = args[i + 1];
            } else {
                std::cerr << "etherctl: unknown or truncated flag '" << args[i] << "'\n";
                return 2;
            }
        }
        return cmd_vault_list(api, folder);
    }
    if (cmd == "vault" && args.size() >= 3 && args[1] == "get") {
        return cmd_vault_get(api, args[2], std::vector<std::string>(args.begin() + 3, args.end()));
    }
    if (cmd == "vault") {
        std::cerr << "etherctl: vault needs 'list' or 'get'\n";
        return 2;
    }

    if (cmd == "stats") {
        return cmd_stats(api);
    }
    if (cmd == "users" && (args.size() == 1 || args[1] == "list")) {
        return cmd_users_list(api);
    }
    if (cmd == "users" && args.size() >= 4 && args[1] == "create") {
        json::object body{{"username", args[2]}, {"password", args[3]}};
        const int flags = collect_flags(args, 4, body);
        if (flags != 0) {
            return flags;
        }
        std::cout << pretty(api.admin_send("POST", "/api/v1/admin/users", json::serialize(body)))
                  << "\n";
        return 0;
    }
    if (cmd == "users" && args.size() >= 3 && args[1] == "patch") {
        json::object body;
        const int flags = collect_flags(args, 3, body);
        if (flags != 0) {
            return flags;
        }
        if (body.empty()) {
            std::cerr << "etherctl: users patch needs at least one of --role --quota "
                         "--disable --enable\n";
            return 2;
        }
        std::cout << pretty(api.admin_send("PATCH", "/api/v1/admin/users/" + args[2],
                                           json::serialize(body)))
                  << "\n";
        return 0;
    }
    if (cmd == "gc") {
        std::cout << pretty(api.admin_send("POST", "/api/v1/admin/gc", "{}")) << "\n";
        return 0;
    }
    if (cmd == "settings" && (args.size() == 1 || args[1] == "get")) {
        const json::object v = json::parse(api.admin_get("/api/v1/admin/settings")).as_object();
        std::cout << "space_grace_days: " << v.at("space_grace_days") << "\n"
                  << "user_grace_days: " << v.at("user_grace_days") << "\n"
                  << "trash_grace_days: " << v.at("trash_grace_days") << "\n"
                  << "registration_mode: " << v.at("registration_mode").as_string() << "\n";
        return 0;
    }
    if (cmd == "settings" && args.size() == 3 &&
        (args[1] == "grace" || args[1] == "user-grace" || args[1] == "trash")) {
        const std::string key =
            args[1] == "grace" ? "space_grace_days"
                               : (args[1] == "user-grace" ? "user_grace_days" : "trash_grace_days");
        const json::object body{{key, parse_int(args[2])}};
        std::cout << pretty(
                         api.admin_send("PATCH", "/api/v1/admin/settings", json::serialize(body)))
                  << "\n";
        return 0;
    }
    if (cmd == "settings" && args.size() == 3 && args[1] == "registration") {
        const json::object body{{"registration_mode", args[2]}};
        std::cout << pretty(
                         api.admin_send("PATCH", "/api/v1/admin/settings", json::serialize(body)))
                  << "\n";
        return 0;
    }
    if (cmd == "audit") {
        std::int64_t limit = 50;
        for (std::size_t i = 1; i + 1 < args.size(); i += 2) {
            if (args[i] == "--limit") {
                limit = std::stoll(args[i + 1]);
            }
        }
        return cmd_audit(api, limit);
    }
    usage();
    return 2;
}

} // namespace

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::exception& err) {
        std::cerr << "etherctl: " << err.what() << "\n";
        return 1;
    }
}
