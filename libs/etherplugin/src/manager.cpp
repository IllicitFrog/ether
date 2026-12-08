// scrii.hpp first: never forward-declare scrii::scrii (shadows the namespace).
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wold-style-cast"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include <scrii.hpp>
#pragma GCC diagnostic pop

#include <algorithm>
#include <boost/json.hpp>
#include <filesystem>
#include <mutex>
#include <spdlog/spdlog.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include <ether/image/image.hpp>
#include <ether/plugin/manager.hpp>

namespace ether::plugin {

namespace {

namespace json = boost::json;
namespace var = scrii::var;

thread_local const host_callbacks* g_active_host = nullptr;

struct host_guard {
    const host_callbacks* prev;
    explicit host_guard(const host_callbacks* next) : prev{g_active_host} { g_active_host = next; }
    ~host_guard() { g_active_host = prev; }
};

scrii::Var nil_var() {
    return scrii::Var(nullptr);
}

scrii::Var str_var(std::string s) {
    return scrii::Var(std::move(s));
}

scrii::Var from_json(const json::value& v) {
    switch (v.kind()) {
    case json::kind::null:
        return nil_var();
    case json::kind::bool_:
        return scrii::Var(v.as_bool());
    case json::kind::int64:
        return scrii::Var(static_cast<int>(v.as_int64()));
    case json::kind::uint64:
        return scrii::Var(static_cast<int>(v.as_uint64()));
    case json::kind::double_:
        return scrii::Var(v.as_double());
    case json::kind::string:
        return str_var(std::string{v.as_string()});
    case json::kind::array: {
        std::vector<scrii::Var> arr;
        arr.reserve(v.as_array().size());
        for (const auto& item : v.as_array()) {
            arr.push_back(from_json(item));
        }
        return scrii::Var(std::move(arr));
    }
    case json::kind::object: {
        var::table tbl;
        for (const auto& [k, val] : v.as_object()) {
            tbl[std::string{k}] = from_json(val);
        }
        return scrii::Var(std::move(tbl));
    }
    }
    return nil_var();
}

json::value to_json(const scrii::Var& v) {
    scrii::Var copy = v; // scrii::Var::get<T>() is non-const
    switch (copy.type_of()) {
    case scrii::var_type::NONE:
        return nullptr;
    case scrii::var_type::BOOLEAN:
        return copy.get<bool>();
    case scrii::var_type::INT:
        return static_cast<std::int64_t>(copy.get<int>());
    case scrii::var_type::FLOAT:
        return static_cast<double>(copy.get<float>());
    case scrii::var_type::DOUBLE:
        return copy.get<double>();
    case scrii::var_type::STRING:
        return json::string{copy.get<std::string>()};
    case scrii::var_type::ARRAY: {
        json::array arr;
        for (const auto& item : copy.get<std::vector<scrii::Var>>()) {
            arr.push_back(to_json(item));
        }
        return arr;
    }
    case scrii::var_type::OBJECT: {
        json::object obj;
        for (const auto& [k, val] : copy.get<var::table>()) {
            obj[k] = to_json(val);
        }
        return obj;
    }
    default:
        return nullptr;
    }
}

std::string string_field(const var::table& obj, const char* key) {
    const auto it = obj.find(key);
    if (it == obj.end() || it->second.type_of() != scrii::var_type::STRING) {
        return {};
    }
    scrii::Var value = it->second;
    return value.get<std::string>();
}

int int_field(const var::table& obj, const char* key, int fallback) {
    const auto it = obj.find(key);
    if (it == obj.end() || it->second.type_of() != scrii::var_type::INT) {
        return fallback;
    }
    scrii::Var value = it->second;
    return value.get<int>();
}

scrii::Var make_ctx_var(const call_context& ctx) {
    var::table tbl;
    tbl["space_id"] = str_var(ctx.space_id);
    tbl["space_name"] = str_var(ctx.space_name);
    tbl["user_id"] = str_var(ctx.user_id);
    tbl["user_email"] = str_var(ctx.user_email);
    tbl["role"] = str_var(ctx.role);
    var::table state;
    for (const auto& [k, v] : ctx.state) {
        state[k] = from_json(v);
    }
    tbl["state"] = scrii::Var(std::move(state));
    return scrii::Var(std::move(tbl));
}

// Host service: image_meta(bytes) -> {taken_at, lat, lon, make, model, width, height} | nil
scrii::Var service_image_meta(std::vector<scrii::Var> args) {
    if (args.empty() || args[0].type_of() != scrii::var_type::STRING) {
        return nil_var();
    }
    const std::string bytes = args[0].get<std::string>();
    const auto meta = ether::image::extract_meta(
        {reinterpret_cast<const std::byte*>(bytes.data()), bytes.size()});
    if (!meta.has_value()) {
        return nil_var();
    }
    var::table out;
    out["taken_at"] = str_var(meta->taken_at);
    out["lat"] = meta->lat.has_value() ? scrii::Var(*meta->lat) : nil_var();
    out["lon"] = meta->lon.has_value() ? scrii::Var(*meta->lon) : nil_var();
    out["make"] = str_var(meta->make);
    out["model"] = str_var(meta->model);
    out["width"] = scrii::Var(meta->width);
    out["height"] = scrii::Var(meta->height);
    return scrii::Var(std::move(out));
}

// Host service: db_put(record_type, data [, opts]) -> id | nil
scrii::Var service_db_put(std::vector<scrii::Var> args) {
    if (g_active_host == nullptr || !g_active_host->db_put || args.size() < 2 ||
        args[0].type_of() != scrii::var_type::STRING) {
        return nil_var();
    }
    const std::string record_type = args[0].get<std::string>();
    const json::value data = to_json(args[1]);
    std::optional<std::string> id;
    std::optional<std::string> node_id;
    std::string sort_key;
    if (args.size() >= 3 && args[2].type_of() == scrii::var_type::OBJECT) {
        const var::table opts = args[2].get<var::table>();
        const std::string id_s = string_field(opts, "id");
        if (!id_s.empty()) {
            id = id_s;
        }
        const std::string node_s = string_field(opts, "node_id");
        if (!node_s.empty()) {
            node_id = node_s;
        }
        sort_key = string_field(opts, "sort_key");
    }
    try {
        return str_var(g_active_host->db_put(record_type, data, id, node_id, sort_key));
    } catch (const std::exception& err) {
        spdlog::warn("plugin db_put failed: {}", err.what());
        return nil_var();
    }
}

// Host service: db_query(record_type [, opts]) -> [{id, node_id, record_type, sort_key, data, ...}]
scrii::Var service_db_query(std::vector<scrii::Var> args) {
    if (g_active_host == nullptr || !g_active_host->db_query || args.empty() ||
        args[0].type_of() != scrii::var_type::STRING) {
        return scrii::Var(std::vector<scrii::Var>{});
    }
    const std::string record_type = args[0].get<std::string>();
    std::optional<std::string> node_id;
    int limit = 200;
    int offset = 0;
    if (args.size() >= 2 && args[1].type_of() == scrii::var_type::OBJECT) {
        const var::table opts = args[1].get<var::table>();
        const std::string node_s = string_field(opts, "node_id");
        if (!node_s.empty()) {
            node_id = node_s;
        }
        limit = std::clamp(int_field(opts, "limit", 200), 1, 1000);
        offset = std::max(0, int_field(opts, "offset", 0));
    }
    try {
        return from_json(g_active_host->db_query(record_type, node_id, limit, offset));
    } catch (const std::exception& err) {
        spdlog::warn("plugin db_query failed: {}", err.what());
        return scrii::Var(std::vector<scrii::Var>{});
    }
}

// Host service: db_delete(id) -> bool
scrii::Var service_db_delete(std::vector<scrii::Var> args) {
    if (g_active_host == nullptr || !g_active_host->db_delete || args.empty() ||
        args[0].type_of() != scrii::var_type::STRING) {
        return scrii::Var(false);
    }
    try {
        return scrii::Var(g_active_host->db_delete(args[0].get<std::string>()));
    } catch (const std::exception& err) {
        spdlog::warn("plugin db_delete failed: {}", err.what());
        return scrii::Var(false);
    }
}

std::vector<std::string> split_lines(const std::string& text) {
    std::vector<std::string> lines;
    std::istringstream in{text};
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        lines.push_back(std::move(line));
    }
    return lines;
}

// Host service: text_diff(old_text, new_text) -> [{op: "eq"|"add"|"del", line: "..."}]
scrii::Var service_text_diff(std::vector<scrii::Var> args) {
    if (args.size() < 2 || args[0].type_of() != scrii::var_type::STRING ||
        args[1].type_of() != scrii::var_type::STRING) {
        return scrii::Var(std::vector<scrii::Var>{});
    }
    const auto a = split_lines(args[0].get<std::string>());
    const auto b = split_lines(args[1].get<std::string>());
    const std::size_t n = a.size();
    const std::size_t m = b.size();
    // Bounded LCS table so large files stay fast inside the sandbox.
    if (n * m > 250'000) {
        return scrii::Var(std::vector<scrii::Var>{});
    }
    std::vector<std::vector<std::size_t>> dp(n + 1, std::vector<std::size_t>(m + 1, 0));
    for (std::size_t i = n; i > 0; --i) {
        for (std::size_t j = m; j > 0; --j) {
            if (a[i - 1] == b[j - 1]) {
                dp[i - 1][j - 1] = dp[i][j] + 1;
            } else {
                dp[i - 1][j - 1] = std::max(dp[i][j - 1], dp[i - 1][j]);
            }
        }
    }
    std::vector<scrii::Var> out;
    std::size_t i = 0;
    std::size_t j = 0;
    auto push = [&](const char* op, const std::string& line) {
        var::table row;
        row["op"] = str_var(op);
        row["line"] = str_var(line);
        out.emplace_back(std::move(row));
    };
    while (i < n && j < m) {
        if (a[i] == b[j]) {
            push("eq", a[i]);
            ++i;
            ++j;
        } else if (dp[i + 1][j] >= dp[i][j + 1]) {
            push("del", a[i]);
            ++i;
        } else {
            push("add", b[j]);
            ++j;
        }
    }
    while (i < n) {
        push("del", a[i++]);
    }
    while (j < m) {
        push("add", b[j++]);
    }
    return scrii::Var(std::move(out));
}

} // namespace

struct manager::engine_box {
    std::mutex mu;
    std::unique_ptr<scrii::scrii> engine;
};

manager::manager(const std::filesystem::path& root) : root_{root} {}

manager::~manager() = default;

std::vector<loaded_plugin> manager::plugins() const {
    std::shared_lock lock{mu_};
    std::vector<loaded_plugin> out = loaded_;
    for (auto& p : out) {
        p.enabled = !disabled_.contains(p.kind);
    }
    return out;
}

bool manager::has_plugin(const std::string& kind) const {
    std::shared_lock lock{mu_};
    return engines_.contains(kind);
}

bool manager::is_enabled(const std::string& kind) const {
    std::shared_lock lock{mu_};
    return kind == "files" || (engines_.contains(kind) && !disabled_.contains(kind));
}

void manager::set_enabled(const std::string& kind, bool enabled) {
    std::unique_lock lock{mu_};
    if (enabled) {
        disabled_.erase(kind);
    } else {
        disabled_.insert(kind);
    }
}

bool manager::knows_kind(const std::string& kind) const {
    return is_enabled(kind);
}

std::string manager::kind_name(const std::string& kind) const {
    if (kind == "files") {
        return "Files";
    }
    std::shared_lock lock{mu_};
    for (const auto& plugin : loaded_) {
        if (plugin.kind == kind) {
            return plugin.name;
        }
    }
    return kind;
}

std::vector<std::string> manager::load_all() {
    std::vector<std::string> failures;
    std::vector<loaded_plugin> next_loaded;
    std::map<std::string, std::shared_ptr<engine_box>> next_engines;

    std::error_code ec;
    if (std::filesystem::is_directory(root_, ec)) {
        for (const auto& entry : std::filesystem::directory_iterator{root_, ec}) {
            if (!entry.is_directory()) {
                continue;
            }
            const std::filesystem::path script = entry.path() / "plugin.scr";
            if (!std::filesystem::is_regular_file(script, ec)) {
                continue;
            }
            auto box = std::make_shared<engine_box>();
            // Generous wall clock: host db calls inside a render count against it.
            box->engine = std::make_unique<scrii::scrii>(
                1, scrii::SandboxLimits{256ull * 1024 * 1024, 5'000'000, 60'000});
            box->engine->insert("image_meta", scrii::Var{var::function{&service_image_meta}},
                                "image_meta(bytes): decode exif/dimensions");
            box->engine->insert("db_put", scrii::Var{var::function{&service_db_put}},
                                "db_put(type, data, opts?): store plugin record");
            box->engine->insert("db_query", scrii::Var{var::function{&service_db_query}},
                                "db_query(type, opts?): query plugin records");
            box->engine->insert("db_delete", scrii::Var{var::function{&service_db_delete}},
                                "db_delete(id): delete plugin record");
            box->engine->insert("text_diff", scrii::Var{var::function{&service_text_diff}},
                                "text_diff(old, new): line-level diff");

            const auto run = box->engine->exec_file(script);
            if (!run.ok()) {
                failures.push_back(script.string() + ": " + run.status_name() + ": " + run.msg());
                continue;
            }
            loaded_plugin meta;
            meta.path = script.string();
            try {
                scrii::Var manifest = box->engine->at("plugin");
                if (manifest.type_of() != scrii::var_type::OBJECT) {
                    throw std::runtime_error{"missing top-level `plugin` object"};
                }
                const var::table fields = manifest.get<var::table>();
                meta.kind = string_field(fields, "kind");
                meta.name = string_field(fields, "name");
                meta.icon = string_field(fields, "icon");
                if (meta.icon.empty()) {
                    meta.icon = "file";
                }
                meta.version = int_field(fields, "version", 1);
            } catch (const std::exception& err) {
                failures.push_back(script.string() + ": " + err.what());
                continue;
            }
            if (meta.kind.empty() || meta.kind == "files") {
                failures.push_back(script.string() + ": kind must be set and not 'files'");
                continue;
            }
            if (meta.name.empty()) {
                meta.name = meta.kind;
            }
            spdlog::info("plugin loaded: kind={} name={} ({})", meta.kind, meta.name, meta.path);
            next_engines[meta.kind] = std::move(box);
            next_loaded.push_back(std::move(meta));
        }
    }
    std::sort(next_loaded.begin(), next_loaded.end(),
              [](const loaded_plugin& a, const loaded_plugin& b) { return a.kind < b.kind; });
    {
        std::unique_lock lock{mu_};
        loaded_ = std::move(next_loaded);
        engines_ = std::move(next_engines);
    }
    return failures;
}

void manager::on_commit(const std::string& kind, const call_context& ctx, const commit_event& event,
                        const host_callbacks& host) {
    std::shared_ptr<engine_box> box;
    {
        std::shared_lock lock{mu_};
        if (disabled_.contains(kind)) {
            return;
        }
        const auto it = engines_.find(kind);
        if (it == engines_.end()) {
            return;
        }
        box = it->second;
    }
    std::scoped_lock lock{box->mu};
    host_guard guard{&host};
    try {
        scrii::Var hook = box->engine->at("on_commit");
        if (hook.type_of() != scrii::var_type::FUNCTION) {
            return;
        }
        var::table ev;
        ev["node_id"] = str_var(event.node_id);
        ev["version_id"] = str_var(event.version_id);
        ev["name"] = str_var(event.name);
        ev["size"] = scrii::Var(static_cast<int>(event.size));
        ev["bytes"] = str_var(
            std::string{reinterpret_cast<const char*>(event.bytes.data()), event.bytes.size()});
        std::vector<scrii::Var> args{make_ctx_var(ctx), scrii::Var(std::move(ev))};
        (void)hook.get<var::function>()(args);
    } catch (const std::exception& err) {
        spdlog::warn("plugin {} on_commit failed: {}", kind, err.what());
    }
}

json::value manager::render(const std::string& kind, const call_context& ctx,
                            const host_callbacks& host) {
    std::shared_ptr<engine_box> box;
    {
        std::shared_lock lock{mu_};
        if (disabled_.contains(kind)) {
            return json::object{{"type", "empty"}, {"title", "Plugin disabled"}};
        }
        const auto it = engines_.find(kind);
        if (it == engines_.end()) {
            return json::object{{"type", "empty"}, {"title", "Plugin not loaded"}};
        }
        box = it->second;
    }
    std::scoped_lock lock{box->mu};
    host_guard guard{&host};
    try {
        scrii::Var hook = box->engine->at("render");
        if (hook.type_of() != scrii::var_type::FUNCTION) {
            return json::object{{"type", "empty"}, {"title", "Plugin has no render() hook"}};
        }
        std::vector<scrii::Var> args{make_ctx_var(ctx)};
        return to_json(hook.get<var::function>()(args));
    } catch (const std::exception& err) {
        spdlog::warn("plugin {} render failed: {}", kind, err.what());
        return json::object{{"type", "empty"}, {"title", "Plugin error"}, {"subtitle", err.what()}};
    }
}

action_result manager::on_action(const std::string& kind, const call_context& ctx,
                                 const std::string& action, const json::object& payload,
                                 const host_callbacks& host) {
    action_result out;
    out.state = ctx.state;
    std::shared_ptr<engine_box> box;
    {
        std::shared_lock lock{mu_};
        if (disabled_.contains(kind)) {
            out.toast = "Plugin is disabled";
            return out;
        }
        const auto it = engines_.find(kind);
        if (it == engines_.end()) {
            return out;
        }
        box = it->second;
    }
    std::scoped_lock lock{box->mu};
    host_guard guard{&host};
    try {
        scrii::Var hook = box->engine->at("on_action");
        if (hook.type_of() != scrii::var_type::FUNCTION) {
            return out;
        }
        std::vector<scrii::Var> args{make_ctx_var(ctx), str_var(action), from_json(payload)};
        const json::value res = to_json(hook.get<var::function>()(args));
        if (res.is_object()) {
            const auto& obj = res.as_object();
            if (const auto* s = obj.if_contains("state"); s != nullptr && s->is_object()) {
                out.state = s->as_object();
            }
            if (const auto* t = obj.if_contains("toast"); t != nullptr && t->is_string()) {
                out.toast = std::string{t->as_string()};
            }
        }
    } catch (const std::exception& err) {
        spdlog::warn("plugin {} on_action({}) failed: {}", kind, action, err.what());
        out.toast = std::string{"Plugin error: "} + err.what();
    }
    return out;
}

} // namespace ether::plugin
