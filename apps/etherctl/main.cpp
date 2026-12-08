// etherctl — headless admin CLI for a running etherd instance.
//
//   etherctl [--host H] [--port P] [--token T | --email E --password P] CMD ...
//
// Commands:
//   health                          GET /healthz summary
//   stats                           users/spaces/nodes/chunks/storage/plugins
//   users [list]                    list users (role, disabled, quota, usage)
//   users create EMAIL PASSWORD [--role admin|user] [--quota BYTES]
//   users patch ID [--role R] [--disable|--enable] [--quota BYTES]
//   plugins [list]                  list plugin bundles + enabled state
//   plugins enable KIND             enable a plugin
//   plugins disable KIND            disable a plugin (existing data kept)
//   plugins reload                  hot-reload bundles from the plugins dir
//   gc                              run chunk GC + retention prune
//   settings [get | grace N]        read/set the deleted-space grace days
//   audit [--limit N]               tail the audit log (newest first)

#include <boost/json.hpp>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include <ether/client/api.hpp>

namespace {

namespace json = boost::json;
using ether::client::api_client;

struct settings {
    std::string host = "127.0.0.1";
    std::string port = "8080";
    bool tls = true;     // https everywhere; --plain opts out for dev servers
    bool verify = false; // accept self-signed LAN certificates by default
    std::string token;
    std::string email;
    std::string password;
};

void usage() {
    std::cerr << "usage: etherctl [--host H] [--port P] [--token T | --email E --password P] "
                 "health | stats | users [list|create|patch] | plugins [list|enable|disable|reload]"
                 " | gc | settings [get | grace N] | audit [--limit N]\n";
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
        } else if (!s.email.empty() && !s.password.empty()) {
            api.login(s.email, s.password);
        } else {
            const char* env = std::getenv("ETHER_TOKEN");
            if (env != nullptr && *env != '\0') {
                api.set_token(env);
            } else {
                std::cerr << "etherctl: no credentials (--token, --email/--password or "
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

int cmd_stats(api_client& api) {
    const json::object stats = json::parse(api.admin_get("/api/v1/admin/stats")).as_object();
    std::cout << "users:            " << stats.at("users") << "\n"
              << "spaces:           " << stats.at("spaces") << "\n"
              << "nodes (live):     " << stats.at("nodes") << "\n"
              << "chunks:           " << stats.at("chunks") << "\n"
              << "storage:          " << human_bytes(stats.at("storage_bytes").as_int64()) << "\n"
              << "plugins enabled:  " << stats.at("plugins_enabled") << " / "
              << stats.at("plugins_loaded") << "\n";
    return 0;
}

int cmd_users_list(api_client& api) {
    const json::array users = json::parse(api.admin_get("/api/v1/admin/users")).as_array();
    for (const auto& value : users) {
        const auto& u = value.as_object();
        std::cout << u.at("id").as_string() << "  " << u.at("email").as_string() << "  ["
                  << u.at("role").as_string() << "]";
        if (u.at("disabled").as_bool()) {
            std::cout << "  DISABLED";
        }
        std::cout << "  quota " << human_bytes(u.at("quota_bytes").as_int64()) << "  used "
                  << human_bytes(u.at("used_bytes").as_int64()) << "\n";
    }
    return 0;
}

int cmd_plugins_list(api_client& api) {
    const json::array plugins = json::parse(api.admin_get("/api/v1/admin/plugins")).as_array();
    for (const auto& value : plugins) {
        const auto& p = value.as_object();
        std::cout << p.at("kind").as_string() << "  v" << p.at("version").as_int64() << "  "
                  << p.at("name").as_string() << "  "
                  << (p.at("enabled").as_bool() ? "[enabled]" : "[DISABLED]") << "  "
                  << p.at("path").as_string() << "\n";
    }
    return 0;
}

int cmd_audit(api_client& api, std::int64_t limit) {
    std::string body = api.admin_get("/api/v1/admin/audit?limit=" + std::to_string(limit));
    const json::array rows = json::parse(body).as_array();
    for (const auto& value : rows) {
        const auto& r = value.as_object();
        std::cout << r.at("id") << "  " << r.at("created_at").as_string() << "  "
                  << r.at("actor_email").as_string() << "  " << r.at("action").as_string();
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
        } else if (arg == "--email" && i + 1 < argc) {
            s.email = argv[++i];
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
        std::cout << "ok (server at " << s.host << ":" << s.port << ")\n";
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
        json::object body{{"email", args[2]}, {"password", args[3]}};
        for (std::size_t i = 4; i + 1 < args.size() + 1 && i < args.size(); i += 2) {
            if (args[i] == "--role" && i + 1 < args.size()) {
                body["role"] = args[i + 1];
            } else if (args[i] == "--quota" && i + 1 < args.size()) {
                body["quota_bytes"] = std::stoll(args[i + 1]);
            }
        }
        std::cout << pretty(api.admin_send("POST", "/api/v1/admin/users", json::serialize(body)))
                  << "\n";
        return 0;
    }
    if (cmd == "users" && args.size() >= 3 && args[1] == "patch") {
        json::object body;
        for (std::size_t i = 3; i + 1 < args.size(); i += 2) {
            if (args[i] == "--role") {
                body["role"] = args[i + 1];
            } else if (args[i] == "--quota") {
                body["quota_bytes"] = std::stoll(args[i + 1]);
            } else if (args[i] == "--disable") {
                body["disabled"] = true;
            } else if (args[i] == "--enable") {
                body["disabled"] = false;
            }
        }
        std::cout << pretty(api.admin_send("PATCH", "/api/v1/admin/users/" + args[2],
                                           json::serialize(body)))
                  << "\n";
        return 0;
    }
    if (cmd == "plugins" && (args.size() == 1 || args[1] == "list")) {
        return cmd_plugins_list(api);
    }
    if (cmd == "plugins" && args.size() == 3 && (args[1] == "enable" || args[1] == "disable")) {
        const json::object body{{"enabled", args[1] == "enable"}};
        std::cout << pretty(api.admin_send("PATCH", "/api/v1/admin/plugins/" + args[2],
                                           json::serialize(body)))
                  << "\n";
        return 0;
    }
    if (cmd == "plugins" && args.size() == 2 && args[1] == "reload") {
        std::cout << pretty(api.admin_send("POST", "/api/v1/admin/plugins/reload", "{}")) << "\n";
        return 0;
    }
    if (cmd == "gc") {
        std::cout << pretty(api.admin_send("POST", "/api/v1/admin/gc", "{}")) << "\n";
        return 0;
    }
    if (cmd == "settings" && (args.size() == 1 || args[1] == "get")) {
        const json::object settings =
            json::parse(api.admin_get("/api/v1/admin/settings")).as_object();
        std::cout << "space_grace_days: " << settings.at("space_grace_days") << "\n";
        return 0;
    }
    if (cmd == "settings" && args.size() == 3 && args[1] == "grace") {
        const json::object body{{"space_grace_days", std::stoll(args[2])}};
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
