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
//   sync                             one pass over every [[sync]] pair in
//                                    ctl.toml (space = folder) — the shape a
//                                    systemd timer calls once a day
//   sync PATH                        one pass for a single configured pair
//   sync --add PATH --space NAME [--direction both|push|pull]
//   sync --remove PATH | --list
//
// Admin commands (admin role):
//   health                           authed round trip (GET /api/v1/admin/ping;
//                                    the /healthz route lives on the ops port)
//   stats                            local users/spaces/nodes/chunks/storage
//   users [list]                     list local users (role, state, quota, usage)
//   users create U P [--role admin|user] [--quota BYTES] [--email E]
//   users patch ID [--role R] [--disable|--enable] [--quota BYTES]
//   gc                               retention purge + chunk GC
//   backup sync|restore [DEST]       admin archive to/from local fs (docs/deploy)
//   settings [get|grace N|user-grace N|trash N|registration|session-ttl N|sliding]
//   audit [--limit N]                tail the audit log (newest first)
//
// Connection settings resolve as flags > environment > ctl.toml > defaults
// (127.0.0.1:443 over TLS, self-signed certificates accepted). A ctl.toml
// username/password authenticates per invocation — no saved session. Vault master
// passwords are prompted (echo off); scripts can pipe one via stdin or set
// ETHER_VAULT_PASSWORD; the account password accepts ETHER_PASSWORD the same
// way. Neither master password ever reaches the server.

#include <algorithm>
#include <boost/json.hpp>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <ether/content/hash.hpp>

#include <ether/client/api.hpp>
#include <ether/client/config.hpp>
#include <ether/client/sync.hpp>
#include <ether/client/vault_crypto.hpp>

#if defined(_WIN32)
#include <conio.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include <csignal>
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

// The ^C guard needs file-scope state: signal handlers carry no closure.
termios g_prompt_saved;
bool g_prompt_saved_valid = false;

// ^C (or kill) mid-prompt restores echo before dying — a terminal left with
// echo off is the classic footgun of hand-rolled password prompts.
extern "C" void restore_echo_on_signal(int sig) {
    if (g_prompt_saved_valid) {
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &g_prompt_saved);
    }
    std::signal(sig, SIG_DFL);
    std::raise(sig);
}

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
    g_prompt_saved = saved;
    g_prompt_saved_valid = true;
    auto* old_int = std::signal(SIGINT, restore_echo_on_signal);
    auto* old_term = std::signal(SIGTERM, restore_echo_on_signal);
    termios hidden = saved;
    hidden.c_lflag &= static_cast<tcflag_t>(~ECHO);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &hidden);
    std::string line;
    const bool ok = static_cast<bool>(std::getline(std::cin, line));
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved);
    g_prompt_saved_valid = false;
    std::signal(SIGINT, old_int);
    std::signal(SIGTERM, old_term);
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

// The account password for per-invocation auth: the script-safe sibling of
// ETHER_TOKEN — same rule as vault_password, no command-line flag.
std::string env_password_or_prompt() {
    if (const char* env = std::getenv("ETHER_PASSWORD"); env != nullptr && *env != '\0') {
        return env;
    }
    return prompt_password("Password: ");
}

// ---- clipboard -----------------------------------------------------------------

#if defined(_WIN32)

void copy_to_clipboard(const std::string& text, int clear_seconds) {
    // The secret rides stdin, not the command line: process listings must
    // not carry vault secrets.
    FILE* proc = ::_popen("powershell -NoProfile -command \"$Input | Set-Clipboard\"", "w");
    if (proc == nullptr) {
        std::cerr << "etherctl: clipboard copy failed\n";
        std::exit(1);
    }
    std::fwrite(text.data(), 1, text.size(), proc);
    if (::_pclose(proc) != 0) {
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
           "        sync [PATH | --list | --add P --space N | --remove P] [--progress]\n"
           "  admin: health | stats | users [list|create|patch] | gc | audit [--limit N]\n"
           "         backup sync [DEST] | backup restore [DEST]   (admin, see docs/deploy)\n"
           "         settings [get | grace N | user-grace N | trash N | registration "
           "public|approval | session-ttl N | sliding on|off]\n";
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

// ---- backup (disaster recovery) ----------------------------------------------
// backup sync mirrors the whole server into DEST; backup restore pushes a
// mirror into a FRESH server (empty users + spaces) and the admin page arms
// the import. Admin role throughout; the mirror directory is as sensitive as
// the server itself — it carries the master key.

std::string blake3_hex(std::span<const std::byte> bytes) {
    ether::store::hasher h;
    h.update(bytes);
    return ether::store::to_hex(h.finish());
}

void write_mirror_file(const std::filesystem::path& path, std::span<const std::byte> bytes) {
    std::filesystem::create_directories(path.parent_path());
    const auto tmp = path.parent_path() /
                     ("." + path.filename().string() + ".tmp-" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    {
        std::ofstream out{tmp, std::ios::binary | std::ios::trunc};
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
        out.flush();
        if (!out) {
            throw std::runtime_error("cannot write " + tmp.string());
        }
    }
#if !defined(_WIN32)
    // The mirror is as sensitive as the server itself: db.dump carries the
    // users table and master.key carries the store key — never world-readable.
    (void)::chmod(tmp.c_str(), 0600);
#endif
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        throw std::runtime_error("cannot move " + path.string() + ": " + ec.message());
    }
}

std::vector<std::byte> read_mirror_file(const std::filesystem::path& path) {
    std::ifstream in{path, std::ios::binary};
    if (!in) {
        throw std::runtime_error("cannot read " + path.string());
    }
    std::string data{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
    return {reinterpret_cast<const std::byte*>(data.data()),
            reinterpret_cast<const std::byte*>(data.data()) + data.size()};
}

// Runs fn(item, client) over the items on `connections` sibling connections
// and threads; the DR endpoints are many small round trips, exactly the shape
// keep-alive parallelism exists for.
template <typename Item, typename Fn>
std::size_t run_parallel(api_client& api, std::vector<Item> items, int connections, Fn&& fn) {
    const auto count = static_cast<std::size_t>(std::clamp(connections, 1, 8));
    std::vector<api_client> clients;
    clients.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        clients.push_back(api.sibling());
    }
    std::deque<Item> queue{std::make_move_iterator(items.begin()),
                           std::make_move_iterator(items.end())};
    std::mutex m;
    std::condition_variable cv;
    std::size_t remaining = queue.size();
    std::size_t failures = 0;
    std::vector<std::thread> workers;
    for (std::size_t i = 0; i < count; ++i) {
        workers.emplace_back([&queue, &m, &cv, &clients, &fn, &remaining, &failures, i] {
            for (;;) {
                Item item;
                {
                    std::unique_lock lock{m};
                    cv.wait(lock, [&] { return !queue.empty() || remaining == 0; });
                    if (queue.empty()) {
                        return; // every item reached a terminal state
                    }
                    item = std::move(queue.front());
                    queue.pop_front();
                }
                try {
                    fn(item, clients[i]);
                } catch (const std::exception& err) {
                    std::lock_guard print_lock{m};
                    ++failures;
                    std::cerr << "etherctl: " << err.what() << "\n";
                }
                {
                    std::lock_guard lock{m};
                    // --remaining only after the attempt: a crashing worker
                    // must not release the queue while its item is in flight.
                    if (--remaining == 0) {
                        cv.notify_all();
                    } else {
                        cv.notify_one();
                    }
                }
            }
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    return failures;
}

std::set<std::string> walk_mirror_objects(const std::filesystem::path& dest) {
    std::set<std::string> out;
    std::error_code ec;
    for (const auto& shard : std::filesystem::directory_iterator(dest / "objects", ec)) {
        if (!shard.is_directory()) {
            continue;
        }
        for (const auto& entry : std::filesystem::directory_iterator(shard.path(), ec)) {
            if (entry.is_regular_file()) {
                out.insert(shard.path().filename().string() + entry.path().filename().string());
            }
        }
    }
    return out;
}

int cmd_backup_sync(api_client& api, const std::filesystem::path& dest) {
    const auto started = std::chrono::steady_clock::now();
    std::error_code ec;
    std::filesystem::create_directories(dest, ec);
    if (ec) {
        std::cerr << "etherctl: cannot create " << dest.string() << ": " << ec.message() << "\n";
        return 1;
    }

    // The dump rides first, so the mirror's DB never references chunks the
    // object fetch has not brought over yet.
    std::cout << "fetching database dump...\n";
    const auto dump = api.admin_db_dump();
    write_mirror_file(dest / "db.dump", dump);
    std::cout << "db.dump: " << dump.size() << " bytes (blake3 " << blake3_hex(dump) << ")\n";

    try {
        const auto key = api.admin_store_key();
        write_mirror_file(dest / "master.key", key);
        std::cout << "master.key fetched — this mirror directory is now as sensitive as the "
                     "server itself; guard it accordingly\n";
    } catch (const client_error& err) {
        if (err.status() != 404) {
            throw;
        }
        std::cout << "store is unencrypted — no master key to mirror\n";
    }

    std::set<std::string> hashes;
    std::optional<std::string> after;
    do {
        const auto page = api.admin_store_manifest(after, 2000);
        hashes.insert(page.hashes.begin(), page.hashes.end());
        after = page.next;
    } while (after.has_value());
    std::cout << "store manifest: " << hashes.size() << " objects\n";

    const auto local = walk_mirror_objects(dest);
    std::vector<std::string> missing;
    missing.reserve(hashes.size() > local.size() ? hashes.size() - local.size() : 0);
    for (const auto& hash : hashes) {
        if (local.count(hash) == 0) {
            missing.push_back(hash);
        }
    }
    std::cout << "fetching " << missing.size() << " objects...\n";
    std::atomic<std::size_t> fetched{0};
    const std::size_t wanted = missing.size();
    const auto fetch_failures = run_parallel(
        api, std::move(missing), 4, [&dest, &fetched](const std::string& hash, api_client& client) {
            const auto bytes = client.admin_store_object(hash);
            write_mirror_file(dest / "objects" / hash.substr(0, 2) / hash.substr(2), bytes);
            ++fetched;
        });
    if (fetch_failures != 0) {
        std::cerr << "etherctl: " << fetch_failures
                  << " objects failed to fetch — mirror is "
                     "incomplete, rerun to fill the gaps\n";
        return 1;
    }

    // Prune what GC removed on the server since the last mirror run.
    std::size_t pruned = 0;
    for (const auto& hash : local) {
        if (hashes.count(hash) == 0) {
            std::error_code rm_ec;
            std::filesystem::remove(dest / "objects" / hash.substr(0, 2) / hash.substr(2), rm_ec);
            ++pruned;
        }
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    std::cout << "mirror complete: " << hashes.size() << " objects (" << wanted << " fetched, "
              << pruned << " pruned), " << elapsed / 1000 << " s\n";
    return 0;
}

int cmd_backup_restore(api_client& api, const std::filesystem::path& dest) {
    const auto status = json::parse(api.admin_restore_status()).as_object();
    if (!status.at("restore_mode").as_bool()) {
        std::cerr << "etherctl: the server is not in restore mode — restore targets a fresh "
                     "install (one admin, no spaces)\n";
        return 1;
    }

    const auto dump = read_mirror_file(dest / "db.dump");
    const auto local = walk_mirror_objects(dest);
    std::filesystem::path key_path = dest / "master.key";
    std::error_code key_ec;
    const bool has_key = std::filesystem::exists(key_path, key_ec);

    std::cout << "restoring " << local.size() << " objects and a " << dump.size()
              << "-byte database dump (" << (has_key ? "master key included" : "no master key")
              << ")\n";
    std::cout << "the target server must be a FRESH install; confirm: type RESTORE: ";
    std::string answer;
    std::getline(std::cin, answer);
    if (answer != "RESTORE") {
        std::cerr << "etherctl: aborted\n";
        return 1;
    }

    std::cout << "uploading " << local.size() << " objects...\n";
    std::vector<std::string> objects(local.begin(), local.end());
    const auto push_failures = run_parallel(
        api, std::move(objects), 4, [&dest](const std::string& hash, api_client& client) {
            const auto bytes =
                read_mirror_file(dest / "objects" / hash.substr(0, 2) / hash.substr(2));
            client.admin_restore_put_object(hash, bytes);
        });
    if (push_failures != 0) {
        std::cerr << "etherctl: " << push_failures
                  << " objects failed to upload — rerun; the "
                     "server keeps what arrived\n";
        return 1;
    }

    if (has_key) {
        api.admin_restore_put_key(read_mirror_file(key_path));
    }
    constexpr std::size_t kPieceBytes = 4 * 1024 * 1024;
    const unsigned pieces = static_cast<unsigned>((dump.size() + kPieceBytes - 1) / kPieceBytes);
    std::cout << "uploading database dump in " << pieces << " pieces...\n";
    for (unsigned seq = 0; seq < pieces; ++seq) {
        const auto begin = dump.begin() + static_cast<long>(seq * kPieceBytes);
        const auto end =
            dump.begin() + static_cast<long>(std::min<std::uint64_t>(
                               (static_cast<std::uint64_t>(seq) + 1) * kPieceBytes, dump.size()));
        api.admin_restore_put_db_piece(seq, std::span<const std::byte>{begin, end});
    }

    const auto staged =
        json::parse(api.admin_restore_finalize(dump.size(), blake3_hex(dump), local.size()))
            .as_object();
    std::cout << "staged: " << staged.at("objects") << " objects, dump " << staged.at("dump_size")
              << " bytes (blake3 " << staged.at("dump_blake3") << ")\n";
    std::cout << "confirm and Apply on the server's admin page; this CLI waits for the "
                 "restart...\n";
    // The apply ends with etherd exiting (code 42) and systemd restarting it:
    // connection failures are the restart in progress. After the restart the
    // restored database answers — and rejects this CLI's session, which only
    // the fresh server ever knew, with 401. A 401 where the token was valid a
    // minute ago is therefore the SUCCESS signal; a still-valid token with
    // restore mode still on means the apply has not run yet.
    for (int i = 0; i < 300; ++i) {
        std::this_thread::sleep_for(std::chrono::seconds{2});
        try {
            const auto now = json::parse(api.admin_restore_status()).as_object();
            if (!now.at("restore_mode").as_bool()) {
                std::cout << "restore applied — server restarted on the restored data\n";
                return 0;
            }
            if (i % 15 == 0) { // a heartbeat, not a line every 2 s
                std::cout << "waiting for the Apply on the admin page...\n";
            }
        } catch (const client_error& err) {
            if (err.status() == 401) {
                std::cout << "restore applied — server restarted on the restored data (log in "
                             "again: the fresh server's session is gone)\n";
                return 0;
            }
            // 5xx: the apply may be mid-import; keep waiting
        } catch (const std::exception&) {
            // mid-restart: keep waiting
        }
    }
    std::cerr << "etherctl: the server did not leave restore mode — check the admin page\n";
    return 1;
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
    // The paged route answers {entries, total}; older servers sent a bare
    // array. Accept both.
    const auto parsed = json::parse(body);
    const json::array rows =
        parsed.is_array() ? parsed.as_array() : parsed.as_object().at("entries").as_array();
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

// Overwrites a string's bytes in place: freed heap pages should not carry
// plaintext secrets after the CLI exits.
void scrub_string(std::string& s) {
    volatile char* p = reinterpret_cast<volatile char*>(s.data());
    for (std::size_t i = 0; i < s.size(); ++i) {
        p[i] = 0;
    }
    s.clear();
}

// Unlocked vault: derived key, decrypted folder names and entries. The key
// lives only in this struct and dies with it, scrubbed.
struct unlocked_vault {
    std::vector<std::byte> key;
    std::map<std::string, std::string> folder_names; // folder id -> decrypted name
    std::vector<vault_item> items;

    ~unlocked_vault() {
        volatile std::byte* p = reinterpret_cast<volatile std::byte*>(key.data());
        for (std::size_t i = 0; i < key.size(); ++i) {
            p[i] = std::byte{0};
        }
        for (auto& [id, name] : folder_names) {
            scrub_string(name);
        }
        for (auto& item : items) {
            scrub_string(item.id);
            scrub_string(item.folder_id);
            scrub_string(item.entry.title);
            scrub_string(item.entry.url);
            scrub_string(item.entry.username);
            scrub_string(item.entry.secret);
            scrub_string(item.entry.notes);
        }
    }

    unlocked_vault() = default;
    unlocked_vault(unlocked_vault&&) = default;
    unlocked_vault& operator=(unlocked_vault&&) = default;
    unlocked_vault(const unlocked_vault&) = delete;
    unlocked_vault& operator=(const unlocked_vault&) = delete;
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
        username = !conn.username.empty() ? conn.username : prompt_line("Username: ");
    }
    if (password.empty()) {
        password = !conn.password.empty() ? conn.password : env_password_or_prompt();
    } else {
        std::cerr << "etherctl: warning: --password is visible in shell history and process "
                     "lists — prefer the prompt or ETHER_PASSWORD\n";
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

// ---- sync ---------------------------------------------------------------------

std::string normalize_path(const std::string& path) {
    const std::filesystem::path normalized =
        std::filesystem::absolute(std::filesystem::path{path}).lexically_normal();
    std::string out = normalized.string();
    while (out.size() > 1 && out.back() == '/') {
        out.pop_back();
    }
    return out;
}

// Advisory lock per synced folder: overlapping runs (timer + manual, or two
// machines sharing a mount) skip instead of racing state.json. A lock that
// cannot be opened is not contention — it is a failure the pair reports.
class folder_lock {
  public:
    enum class status { held, busy, failed };
    explicit folder_lock(const std::filesystem::path& state_dir) {
#if defined(_WIN32)
        (void)state_dir;
        status_ = status::held; // no lock on this build; runs assume no overlap
#else
        const std::filesystem::path lock_path = state_dir / "lock";
        lock_path_ = lock_path;
        std::filesystem::create_directories(lock_path.parent_path());
        fd_ = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0600);
        if (fd_ < 0) {
            status_ = status::failed;
            return;
        }
        if (flock(fd_, LOCK_EX | LOCK_NB) != 0) {
            ::close(fd_);
            fd_ = -1;
            status_ = status::busy;
            return;
        }
        status_ = status::held;
#endif
    }
    ~folder_lock() {
#if !defined(_WIN32)
        if (fd_ >= 0) {
            flock(fd_, LOCK_UN);
            ::close(fd_);
        }
#endif
    }
    folder_lock(const folder_lock&) = delete;
    folder_lock& operator=(const folder_lock&) = delete;
    [[nodiscard]] status state() const { return status_; }
    [[nodiscard]] const std::filesystem::path& lock_path() const { return lock_path_; }

  private:
    status status_{status::failed};
    std::filesystem::path lock_path_;
#if !defined(_WIN32)
    int fd_{-1};
#endif
};

void print_sync_stats(const ether::client::sync_engine::stats& s, long long elapsed_ms) {
    const std::string hr = human_bytes(static_cast<std::int64_t>(s.pushed_bytes));
    const std::string hl = human_bytes(static_cast<std::int64_t>(s.pulled_bytes));
    std::cout << s.pushed_files << " pushed (" << hr << ", " << s.uploaded_chunks << " chunks up, "
              << s.deduped_chunks << " deduped), " << s.pulled_files << " pulled (" << hl << "), "
              << s.deleted << " deleted, " << s.errors.size() << " errors — " << elapsed_ms / 1000
              << "." << elapsed_ms % 1000 << "s\n";
    for (const auto& error : s.errors) {
        std::cout << "  ! " << error << "\n";
    }
}

// Runs one configured pair: resolve the space name, lock the folder, one
// engine pass. Returns false only on real failures; a busy lock is a skip.
bool run_sync_pair(api_client& api, const ether::client::sync_pair& pair,
                   const std::map<std::string, std::string>& space_ids, bool progress) {
    const auto id = space_ids.find(pair.space);
    if (id == space_ids.end()) {
        std::cerr << "etherctl: " << pair.path << ": no space named '" << pair.space
                  << "' on this account\n";
        return false;
    }
    if (!std::filesystem::is_directory(pair.path)) {
        std::cerr << "etherctl: " << pair.path << ": not a directory (not mounted?)\n";
        return false;
    }
    // Sync state lives in the user's state root, never inside the (possibly
    // read-only) folder — keyed per folder so tray and ctl share one binding.
    auto state_dir = ether::client::state_dir_for(pair.path);
    if (state_dir.empty()) {
        std::cerr << "etherctl: " << pair.path
                  << ": cannot determine a sync state directory (set XDG_STATE_HOME or HOME)\n";
        return false;
    }
    std::error_code state_ec;
    std::filesystem::create_directories(state_dir, state_ec);
    if (state_ec) {
        std::cerr << "etherctl: " << pair.path << ": cannot create sync state dir " << state_dir
                  << ": " << state_ec.message() << "\n";
        return false;
    }
#if !defined(_WIN32)
    // A read-only folder cannot take pushed content or trash — only pull.
    if (pair.direction != "push" && access(pair.path.c_str(), W_OK) != 0) {
        std::cerr << "etherctl: warning: " << pair.path
                  << " is not writable by you — set direction = \"push\" for read-only sources\n";
    }
#endif
    folder_lock lock{state_dir};
    if (lock.state() == folder_lock::status::failed) {
        std::cerr << "etherctl: " << pair.path << ": cannot open sync lock " << lock.lock_path()
                  << " — is the state directory writable?\n";
        return false;
    }
    if (lock.state() == folder_lock::status::busy) {
        std::cout << pair.space << " (" << pair.path << "): skipped — a sync is already running ("
                  << lock.lock_path().string() << ")\n";
        return true;
    }
    ether::client::sync_direction direction = ether::client::sync_direction::both;
    if (pair.direction == "push") {
        direction = ether::client::sync_direction::push;
    } else if (pair.direction == "pull") {
        direction = ether::client::sync_direction::pull;
    }
    // --progress: a live one-line status while the pass runs. In-place on a
    // terminal (250 ms), newline lines for journals (2 s); quiet without it.
    bool progress_drawn = false;
    bool tty_for_progress = false;
    const auto end_progress_line = [&] {
        // In-place mode must release the line before the summary or error.
        if (progress_drawn && tty_for_progress) {
            std::cout << "\n";
        }
    };
    std::function<void(const ether::client::sync_engine::stats&)> on_progress;
    if (progress) {
#if !defined(_WIN32)
        tty_for_progress = isatty(STDOUT_FILENO) != 0;
#endif
        const auto interval = std::chrono::milliseconds{tty_for_progress ? 250 : 2000};
        auto last_draw = std::chrono::steady_clock::now() - interval;
        on_progress = [&, tty_for_progress,
                       interval](const ether::client::sync_engine::stats& s) mutable {
            const auto now = std::chrono::steady_clock::now();
            if (now - last_draw < interval) {
                return;
            }
            last_draw = now;
            progress_drawn = true;
            if (tty_for_progress) {
                std::cout << "\r" << s.pushed_files << " pushed, " << s.pulled_files << " pulled, "
                          << s.deleted << " deleted" << std::flush;
            } else {
                std::cout << s.pushed_files << " pushed, " << s.pulled_files << " pulled, "
                          << s.deleted << " deleted\n"
                          << std::flush;
            }
        };
    }
    const auto started = std::chrono::steady_clock::now();
    try {
        // The ctor validates the root and creates the state directory: a
        // failure here is a per-pair failure like any other, never a whole-
        // run abort.
        ether::client::sync_engine engine{api,
                                          {.root = pair.path,
                                           .space_id = id->second,
                                           .direction = direction,
                                           .state_dir = state_dir,
                                           .on_progress = std::move(on_progress)}};
        const auto stats = engine.sync_once();
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - started)
                                 .count();
        end_progress_line();
        std::string label = pair.space + " (" + pair.path + ")";
        if (pair.direction == "push") {
            label += " [push]";
        } else if (pair.direction == "pull") {
            label += " [pull]";
        }
        std::cout << label << ": ";
        print_sync_stats(stats, elapsed);
        return true;
    } catch (const client_error& err) {
        end_progress_line();
        if (err.status() == 401) {
            std::cerr << "etherctl: " << pair.path << ": session expired — run `etherctl login`\n";
        } else {
            std::cerr << "etherctl: " << pair.path << ": " << err.what() << "\n";
        }
        return false;
    } catch (const std::exception& err) {
        end_progress_line();
        std::cerr << "etherctl: " << pair.path << ": " << err.what() << "\n";
        return false;
    }
}

// `etherctl sync` — one pass over every [[sync]] pair in ctl.toml; the shape
// a systemd timer calls. Management: --add / --remove / --list, or run a
// single configured pair by path.
int cmd_sync(api_client& api, const std::filesystem::path& config_path,
             const std::vector<std::string>& args) {
    bool list = false;
    bool progress = false;
    std::string add_path;
    std::string space;
    std::string direction;
    std::string remove_path;
    std::string run_path;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string& arg = args[i];
        if (arg == "--list") {
            list = true;
        } else if (arg == "--progress") {
            progress = true;
        } else if (arg == "--add" && i + 1 < args.size()) {
            add_path = normalize_path(args[++i]);
        } else if (arg == "--space" && i + 1 < args.size()) {
            space = args[++i];
        } else if (arg == "--direction" && i + 1 < args.size()) {
            direction = args[++i];
        } else if (arg == "--remove" && i + 1 < args.size()) {
            remove_path = normalize_path(args[++i]);
        } else if (!arg.starts_with("--")) {
            run_path = normalize_path(arg);
        } else {
            std::cerr << "etherctl: unknown or truncated flag '" << arg << "'\n";
            return 2;
        }
    }
    const int modes = (list ? 1 : 0) + (add_path.empty() ? 0 : 1) + (remove_path.empty() ? 0 : 1) +
                      (run_path.empty() ? 0 : 1);
    if (modes > 1) {
        std::cerr << "etherctl: sync takes one of --list, --add, --remove or a path\n";
        return 2;
    }

    if (list) {
        for (const auto& pair : ether::client::load_sync_pairs(config_path)) {
            std::cout << pair.path << "  " << pair.space;
            if (!pair.direction.empty() && pair.direction != "both") {
                std::cout << "  [" << pair.direction << "]";
            }
            std::cout << (std::filesystem::is_directory(pair.path) ? "" : "  (missing)") << "\n";
        }
        return 0;
    }

    if (!add_path.empty()) {
        if (space.empty()) {
            std::cerr << "etherctl: sync --add needs --space SPACE_NAME\n";
            return 2;
        }
        if (!direction.empty() && direction != "both" && direction != "push" &&
            direction != "pull") {
            std::cerr << "etherctl: --direction must be both, push or pull\n";
            return 2;
        }
        if (!std::filesystem::is_directory(add_path)) {
            std::cerr << "etherctl: warning: " << add_path
                      << " is not a directory (not mounted yet?)\n";
        }
        auto pairs = ether::client::load_sync_pairs(config_path);
        ether::client::sync_pair pair{
            .space = space, .path = add_path, .direction = direction == "both" ? "" : direction};
        bool replaced = false;
        for (auto& existing : pairs) {
            if (existing.path == add_path) {
                existing = pair;
                replaced = true;
            }
        }
        if (!replaced) {
            pairs.push_back(pair);
        }
        ether::client::save_sync_pairs(config_path, pairs);
        std::cout << (replaced ? "updated" : "added") << " pair: " << space << " = " << add_path;
        if (!direction.empty() && direction != "both") {
            std::cout << " [" << direction << "]";
        }
        std::cout << "\n";
        if (std::filesystem::exists(std::filesystem::path{add_path} / ".ether" / "state.json")) {
            std::cout << "note: existing sync state found in " << add_path
                      << "/.ether — delete it to re-pair from scratch\n";
        }
        return 0;
    }

    if (!remove_path.empty()) {
        auto pairs = ether::client::load_sync_pairs(config_path);
        const auto before = pairs.size();
        pairs.erase(std::remove_if(pairs.begin(), pairs.end(),
                                   [&remove_path](const ether::client::sync_pair& pair) {
                                       return pair.path == remove_path;
                                   }),
                    pairs.end());
        if (pairs.size() == before) {
            std::cerr << "etherctl: no sync pair for " << remove_path << "\n";
            return 1;
        }
        ether::client::save_sync_pairs(config_path, pairs);
        std::cout << "removed pair: " << remove_path << "\n";
        return 0;
    }

    // Default: run every pair (or just the one matching run_path).
    const auto pairs = ether::client::load_sync_pairs(config_path);
    if (pairs.empty()) {
        std::cerr << "etherctl: no sync pairs configured — add one with "
                     "`etherctl sync --add /path --space SPACE_NAME`\n";
        return 1;
    }
    const auto spaces = api.list_spaces();
    std::map<std::string, std::string> space_ids;
    for (const auto& s : spaces) {
        space_ids.try_emplace(s.name, s.id);
    }
    bool any = false;
    int failed = 0;
    for (const auto& pair : pairs) {
        if (!run_path.empty() && pair.path != run_path) {
            continue;
        }
        any = true;
        if (!run_sync_pair(api, pair, space_ids, progress)) {
            ++failed;
        }
    }
    if (!any) {
        std::cerr << "etherctl: no sync pair for " << run_path << " (see `etherctl sync --list`)\n";
        return 1;
    }
    return failed > 0 ? 1 : 0;
}

// ---- dispatch -----------------------------------------------------------------

int run(int argc, char** argv) {
    ether::client::ctl_overrides overrides;
    std::filesystem::path config_path = ether::client::ctl_config_path();
    std::vector<std::string> args;
    std::string flag_username;
    std::string flag_password;
    // Connection flags belong BEFORE the command word (as the usage line
    // reads); everything after it is the command's own argv — a greedy
    // global parse used to steal `login U --password P` and prompt instead.
    bool command_seen = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (command_seen) {
            args.push_back(arg);
            continue;
        }
        if (arg == "--host" && i + 1 < argc) {
            overrides.host = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            overrides.port = argv[++i];
        } else if (arg == "--token" && i + 1 < argc) {
            overrides.token = argv[++i];
            std::cerr << "etherctl: warning: --token is visible in shell history and process "
                         "lists — prefer ETHER_TOKEN or `etherctl login`\n";
        } else if (arg == "--username" && i + 1 < argc) {
            flag_username = argv[++i];
            overrides.username = flag_username;
        } else if (arg == "--password" && i + 1 < argc) {
            flag_password = argv[++i];
            overrides.password = flag_password;
            std::cerr << "etherctl: warning: --password is visible in shell history and process "
                         "lists — prefer the prompt or ETHER_PASSWORD\n";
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
    ctl_connection conn = ether::client::resolve_ctl(file, with_env);
    // Fail closed, like the tray: without a pin (and without --verify) TLS is
    // unverified, so a saved token would ride a MitM-readable channel. Drop
    // it here and from ctl.toml; the next login recaptures the pin.
    if (conn.tls && !conn.verify && !conn.token.empty() && conn.pinned_cert.empty()) {
        conn.token.clear();
        try {
            ctl_config updated = ether::client::load_ctl_config(config_path);
            if (!updated.token.empty()) {
                updated.token.clear();
                ether::client::save_ctl_config(config_path, updated);
            }
        } catch (const std::exception&) {
            // best effort: this run is already tokenless
        }
    }
    api_client api{conn.host, conn.port, conn.tls, conn.verify};
    if (!conn.pinned_cert.empty()) {
        api.set_pinned_cert(conn.pinned_cert);
    }

    const std::string& cmd = args[0];

    if (cmd == "sync") {
        const auto sync_args = std::vector<std::string>(args.begin() + 1, args.end());
        const bool management =
            std::any_of(sync_args.begin(), sync_args.end(), [](const std::string& arg) {
                return arg == "--list" || arg == "--add" || arg == "--remove";
            });
        // Pair management is local — no server talk, no credentials.
        if (management) {
            return cmd_sync(api, config_path, sync_args);
        }
        // Running pairs talks to the server. Same credential order as
        // everything else: saved token first, then a per-invocation login.
        if (!conn.token.empty()) {
            api.set_token(conn.token);
            return cmd_sync(api, config_path, sync_args);
        }
        if (conn.username.empty()) {
            std::cerr << "etherctl: no credentials — run `etherctl login`, or set "
                         "username/password in ctl.toml\n";
            return 1;
        }
        try {
            api.login(conn.username,
                      !conn.password.empty() ? conn.password : env_password_or_prompt());
        } catch (const std::exception& err) {
            std::cerr << "etherctl: auth failed: " << err.what() << "\n";
            return 1;
        }
        // The throwaway session must live for the whole pass: the logout
        // guard's scope wraps the sync call itself, not just the login.
        struct session_cleanup {
            api_client& api;
            ~session_cleanup() {
                try {
                    api.logout();
                } catch (const std::exception&) {
                }
            }
        } cleanup{api};
        return cmd_sync(api, config_path, sync_args);
    }

    // login/logout manage credentials themselves; everything else needs auth.
    if (cmd == "login") {
        return cmd_login(api, file, conn, config_path,
                         std::vector<std::string>(args.begin() + 1, args.end()));
    }
    if (cmd == "logout") {
        return cmd_logout(api, conn, config_path);
    }

    // Account auth: a saved token wins; otherwise username/password (flags or
    // ctl.toml) log in per invocation — a nightly tool keeps no session. The
    // cleanup guard logs that throwaway session out when the command ends.
    bool owns_session = false;
    try {
        if (!conn.token.empty()) {
            api.set_token(conn.token);
        } else {
            const std::string username = !flag_username.empty() ? flag_username : conn.username;
            const std::string password = !flag_password.empty() ? flag_password : conn.password;
            if (username.empty()) {
                std::cerr << "etherctl: no credentials — run `etherctl login`, pass "
                             "--token/--username, or set username/password in ctl.toml\n";
                return 1;
            }
            api.login(username, !password.empty() ? password : env_password_or_prompt());
            owns_session = true;
        }
    } catch (const std::exception& err) {
        std::cerr << "etherctl: auth failed: " << err.what() << "\n";
        return 1;
    }
    struct session_cleanup {
        api_client& api;
        bool owns;
        ~session_cleanup() {
            if (owns) {
                try {
                    api.logout();
                } catch (const std::exception&) {
                    // best effort — the session dies with its TTL anyway
                }
            }
        }
    } cleanup{api, owns_session};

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
    if (cmd == "backup") {
        if (args.size() < 2 || (args[1] != "sync" && args[1] != "restore")) {
            std::cerr << "etherctl: backup takes `sync [DEST]` or `restore [DEST]`\n";
            return 2;
        }
        const auto dest =
            args.size() >= 3 ? std::filesystem::path{args[2]} : std::filesystem::current_path();
        if (args[1] == "sync") {
            return cmd_backup_sync(api, dest);
        }
        return cmd_backup_restore(api, dest);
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
        // Defaults mirror the server's read_settings fallbacks: an older
        // server missing a dial prints its default instead of failing here.
        const auto num = [&v](const char* key, long long dflt) {
            const auto* n = v.if_contains(key);
            return n != nullptr && n->is_int64() ? n->as_int64() : dflt;
        };
        const auto text = [&v](const char* key, const char* dflt) {
            const auto* n = v.if_contains(key);
            return n != nullptr && n->is_string() ? std::string{n->as_string()} : std::string{dflt};
        };
        const auto yes = [&v](const char* key) {
            const auto* n = v.if_contains(key);
            return n != nullptr && n->is_bool() && n->as_bool();
        };
        std::cout << "space_grace_days: " << num("space_grace_days", 30) << "\n"
                  << "user_grace_days: " << num("user_grace_days", 30) << "\n"
                  << "trash_grace_days: " << num("trash_grace_days", 30) << "\n"
                  << "registration_mode: " << text("registration_mode", "public") << "\n"
                  << "session_ttl_days: " << num("session_ttl_days", 7) << "\n"
                  << "session_sliding: " << (yes("session_sliding") ? "on" : "off") << "\n";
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
    if (cmd == "settings" && args.size() == 3 && args[1] == "session-ttl") {
        const json::object body{{"session_ttl_days", parse_int(args[2])}};
        std::cout << pretty(
                         api.admin_send("PATCH", "/api/v1/admin/settings", json::serialize(body)))
                  << "\n";
        return 0;
    }
    if (cmd == "settings" && args.size() == 3 && args[1] == "sliding") {
        if (args[2] != "on" && args[2] != "off") {
            std::cerr << "etherctl: sliding is on or off\n";
            return 2;
        }
        const json::object body{{"session_sliding", args[2] == "on"}};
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
        for (std::size_t i = 1; i < args.size(); i += 2) {
            if (args[i] == "--limit" && i + 1 < args.size()) {
                limit = parse_int(args[i + 1]);
            } else {
                std::cerr << "etherctl: unknown or truncated flag '" << args[i] << "'\n";
                return 2;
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
