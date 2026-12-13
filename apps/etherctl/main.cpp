// etherctl — headless admin CLI for a running etherd instance.
//
//   etherctl [--host H] [--port P] [--plain] [--token T | --username U --password P] CMD ...
//
// Commands (all but usage need admin credentials):
//   health                          authed round trip (GET /api/v1/admin/ping;
//                                   the /healthz route lives on the ops port)
//   stats                           local users/spaces/nodes/chunks/storage
//   users [list]                    list local users (role, state, quota, usage)
//   users create U P [--role admin|user] [--quota BYTES] [--email E]
//   users patch ID [--role R] [--disable|--enable] [--quota BYTES]
//   gc                              retention purge + chunk GC
//   settings [get | grace N | user-grace N | trash N | registration public|approval]
//   audit [--limit N]               tail the audit log (newest first)

#include <algorithm>
#include <boost/json.hpp>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include <ether/client/api.hpp>

namespace {

namespace json = boost::json;
using ether::client::api_client;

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

struct settings {
    std::string host = "127.0.0.1";
    std::string port = "8080";
    bool tls = true;     // https everywhere; --plain opts out for dev servers
    bool verify = false; // accept self-signed LAN certificates by default
    std::string token;
    std::string username;
    std::string password;
};

void usage() {
    std::cerr
        << "usage: etherctl [--host H] [--port P] [--plain] "
           "[--token T | --username U --password P]\n"
           "  health | stats | users [list|create|patch] | gc | audit [--limit N]\n"
           "  settings [get | grace N | user-grace N | trash N | registration public|approval]\n";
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

bool auth(settings& s) {
    try {
        api_client api{s.host, s.port, s.tls, s.verify};
        if (!s.token.empty()) {
            api.set_token(s.token);
        } else if (!s.username.empty() && !s.password.empty()) {
            api.login(s.username, s.password);
        } else {
            const char* env = std::getenv("ETHER_TOKEN");
            if (env != nullptr && *env != '\0') {
                api.set_token(env);
            } else {
                std::cerr << "etherctl: no credentials (--token, --username/--password or "
                             "ETHER_TOKEN)\n";
                return false;
            }
        }
        s.token = api.token();
    } catch (const std::exception& err) {
        std::cerr << "etherctl: auth failed: " << err.what() << "\n";
        return false;
    }
    return true;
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

int run(int argc, char** argv) {
    settings s;
    std::vector<std::string> args;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--host" && i + 1 < argc) {
            s.host = argv[++i];
        } else if (arg == "--port" && i + 1 < argc) {
            s.port = argv[++i];
        } else if (arg == "--token" && i + 1 < argc) {
            s.token = argv[++i];
        } else if (arg == "--username" && i + 1 < argc) {
            s.username = argv[++i];
        } else if (arg == "--password" && i + 1 < argc) {
            s.password = argv[++i];
        } else if (arg == "--plain") {
            s.tls = false;
        } else if (arg == "--verify") {
            s.verify = true;
        } else {
            args.push_back(arg);
        }
    }
    if (args.empty()) {
        usage();
        return 2;
    }
    api_client api{s.host, s.port, s.tls, s.verify};

    if (args[0] == "health") {
        // A real round trip, not a local echo: the authed admin ping rides
        // the API listener and resolves the session against the database.
        // (/healthz lives on the ops port, which this CLI does not target.)
        if (!auth(s)) {
            return 1;
        }
        api.set_token(s.token);
        const auto pong = json::parse(api.admin_get("/api/v1/admin/ping")).as_object();
        std::cout << "ok (server at " << s.host << ':' << s.port << ", admin "
                  << pong.at("user").as_string() << ")\n";
        return 0;
    }

    if (!auth(s)) {
        return 1;
    }
    api.set_token(s.token);

    const std::string& cmd = args[0];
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
