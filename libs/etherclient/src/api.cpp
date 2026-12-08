#include "ether/client/api.hpp"

#include <boost/json.hpp>
#include <fstream>

#include <ether/content/chunker.hpp>
#include <ether/content/compress.hpp>
#include <ether/content/hash.hpp>

namespace ether::client {

namespace json = boost::json;

namespace {

void check(const http_response& res) {
    if (res.status >= 200 && res.status < 300) {
        return;
    }
    std::string title = "request failed (" + std::to_string(res.status) + ")";
    std::string detail;
    if (res.content_type.find("application/problem+json") != std::string::npos) {
        try {
            const auto problem = json::parse(res.body).as_object();
            if (auto it = problem.find("title"); it != problem.end() && it->value().is_string()) {
                title = std::string{it->value().as_string()};
            }
            if (auto it = problem.find("detail"); it != problem.end() && it->value().is_string()) {
                detail = std::string{it->value().as_string()};
            }
        } catch (const std::exception&) {
            /* unparseable problem body: keep the generic title */
        }
    }
    throw client_error(res.status, std::move(title), std::move(detail));
}

const json::value& field(const json::object& obj, std::string_view key) {
    const auto it = obj.find(key);
    if (it == obj.end() || it->value().is_null()) {
        static const json::value kNull;
        return kNull;
    }
    return it->value();
}

std::string opt_string(const json::object& obj, std::string_view key) {
    const auto& value = field(obj, key);
    return value.is_string() ? std::string{value.as_string()} : std::string{};
}

remote_node parse_node(const json::object& obj) {
    remote_node node;
    node.id = opt_string(obj, "id");
    node.space_id = opt_string(obj, "space_id");
    node.name = opt_string(obj, "name");
    node.is_dir = field(obj, "is_dir").is_bool() && field(obj, "is_dir").as_bool();
    if (const auto& size = field(obj, "size"); size.is_int64()) {
        node.size = size.as_int64();
    }
    const auto& parent = field(obj, "parent_id");
    node.parent_id = parent.is_string()
                         ? std::optional<std::string>{std::string{parent.as_string()}}
                         : std::nullopt;
    const auto& version = field(obj, "current_version_id");
    node.current_version_id = version.is_string()
                                  ? std::optional<std::string>{std::string{version.as_string()}}
                                  : std::nullopt;
    return node;
}

} // namespace

api_client::api_client(std::string host, std::string port, bool tls, bool verify)
    : http_(std::move(host), std::move(port), tls, verify) {}

http_response api_client::send_json(std::string_view target, std::string_view body_text) {
    const std::span<const std::byte> bytes{reinterpret_cast<const std::byte*>(body_text.data()),
                                           body_text.size()};
    return send("POST", target, bytes, "application/json");
}

http_response api_client::send(std::string_view method, std::string_view target,
                               std::span<const std::byte> body, std::string_view content_type) {
    std::map<std::string, std::string> headers;
    if (!token_.empty()) {
        headers["Authorization"] = "Bearer " + token_;
    }
    return http_.request(method, target, body, content_type, headers);
}

void api_client::register_account(std::string_view email, std::string_view password) {
    const json::object body{{"email", std::string{email}}, {"password", std::string{password}}};
    const auto res = send_json("/api/v1/auth/register", json::serialize(body));
    if (res.status == 409) {
        return; // already registered: sign in instead
    }
    check(res);
}

void api_client::login(std::string_view email, std::string_view password) {
    const json::object body{{"email", std::string{email}}, {"password", std::string{password}}};
    const auto res = send_json("/api/v1/auth/login", json::serialize(body));
    check(res);
    const auto out = json::parse(res.body).as_object();
    token_ = opt_string(out, "token");
    const auto* user = out.find("user");
    if (user != out.end() && user->value().is_object()) {
        email_ = opt_string(user->value().as_object(), "email");
    }
    if (token_.empty()) {
        throw client_error(500, "Malformed login response");
    }
}

void api_client::logout() {
    if (token_.empty()) {
        return;
    }
    try {
        check(send("POST", "/api/v1/auth/logout", {}, ""));
    } catch (const client_error&) {
        /* the session may already be gone */
    }
    token_.clear();
}

bool api_client::token_valid() {
    if (token_.empty()) {
        return false;
    }
    try {
        check(send("GET", "/api/v1/me", {}, ""));
        return true;
    } catch (const client_error&) {
        return false;
    }
}

std::vector<remote_space> api_client::list_spaces() {
    const auto res = send("GET", "/api/v1/spaces", {}, "");
    check(res);
    std::vector<remote_space> out;
    const auto parsed = json::parse(res.body);
    for (const auto& value : parsed.as_array()) {
        const auto& obj = value.as_object();
        remote_space space;
        space.id = opt_string(obj, "id");
        space.name = opt_string(obj, "name");
        const std::string kind = opt_string(obj, "kind");
        if (!kind.empty()) {
            space.kind = kind;
        }
        if (const auto& seq = field(obj, "seq"); seq.is_int64()) {
            space.seq = seq.as_int64();
        }
        out.push_back(std::move(space));
    }
    return out;
}

remote_space api_client::create_space(std::string_view name, std::string_view kind) {
    const json::object body{{"name", std::string{name}}, {"kind", std::string{kind}}};
    const auto res = send_json("/api/v1/spaces", json::serialize(body));
    check(res);
    const auto parsed = json::parse(res.body);
    const auto& obj = parsed.as_object();
    remote_space space;
    space.id = opt_string(obj, "id");
    space.name = opt_string(obj, "name");
    const std::string k = opt_string(obj, "kind");
    if (!k.empty()) {
        space.kind = k;
    }
    return space;
}

void api_client::delete_space(std::string_view space_id) {
    check(send("DELETE", "/api/v1/spaces/" + std::string{space_id}, {}, ""));
}

void api_client::restore_space(std::string_view space_id) {
    check(send_json("/api/v1/spaces/" + std::string{space_id} + "/restore", "{}"));
}

std::vector<api_client::deleted_space_row> api_client::deleted_spaces() {
    const auto res = send("GET", "/api/v1/deleted-spaces", {}, "");
    check(res);
    std::vector<deleted_space_row> out;
    const auto parsed = json::parse(res.body);
    for (const auto& value : parsed.as_array()) {
        const auto& obj = value.as_object();
        deleted_space_row row;
        row.id = opt_string(obj, "id");
        row.name = opt_string(obj, "name");
        row.kind = opt_string(obj, "kind");
        row.deleted_at = opt_string(obj, "deleted_at");
        if (const auto& d = field(obj, "days_left"); d.is_int64()) {
            row.days_left = static_cast<int>(d.as_int64());
        }
        out.push_back(std::move(row));
    }
    return out;
}

void api_client::change_password(std::string_view current, std::string_view next) {
    const json::object body{{"current", std::string{current}}, {"next", std::string{next}}};
    check(send_json("/api/v1/auth/password", json::serialize(body)));
}

std::vector<remote_node> api_client::list_children(std::string_view space_id,
                                                   const std::optional<std::string>& parent_id) {
    std::string target = "/api/v1/spaces/" + std::string{space_id} + "/nodes?parent_id=";
    target += parent_id.has_value() ? *parent_id : std::string{"root"};
    const auto res = send("GET", target, {}, "");
    check(res);
    std::vector<remote_node> out;
    for (const auto& value : json::parse(res.body).as_array()) {
        out.push_back(parse_node(value.as_object()));
    }
    return out;
}

std::vector<std::byte> api_client::download(std::string_view node_id) {
    const auto res = send("GET", "/api/v1/nodes/" + std::string{node_id} + "/content", {}, "");
    check(res);
    return {reinterpret_cast<const std::byte*>(res.body.data()),
            reinterpret_cast<const std::byte*>(res.body.data()) + res.body.size()};
}

std::vector<remote_post> api_client::list_posts(std::string_view space_id) {
    const auto res = send("GET", "/api/v1/spaces/" + std::string{space_id} + "/posts", {}, "");
    check(res);
    std::vector<remote_post> out;
    for (const auto& value : json::parse(res.body).as_array()) {
        const auto& obj = value.as_object();
        remote_post post;
        post.id = opt_string(obj, "id");
        if (const auto& parent = field(obj, "parent_id"); parent.is_string()) {
            post.parent_id = std::string{parent.as_string()};
        }
        post.author_email = opt_string(obj, "author_email");
        post.title = opt_string(obj, "title");
        post.body_md = opt_string(obj, "body_md");
        post.created_at = opt_string(obj, "created_at");
        out.push_back(std::move(post));
    }
    return out;
}

remote_post api_client::create_post(std::string_view space_id, std::string_view body_md,
                                    const std::optional<std::string>& parent_id,
                                    std::string_view title) {
    json::object body{{"body_md", std::string{body_md}}, {"title", std::string{title}}};
    if (parent_id.has_value()) {
        body["parent_id"] = std::string{*parent_id};
    }
    const auto res =
        send_json("/api/v1/spaces/" + std::string{space_id} + "/posts", json::serialize(body));
    check(res);
    // Bind by value: as_object() on the parse temporary returns a reference the
    // temporary does not outlive.
    const json::object obj = json::parse(res.body).as_object();
    remote_post post;
    post.id = opt_string(obj, "id");
    if (const auto& parent = field(obj, "parent_id"); parent.is_string()) {
        post.parent_id = std::string{parent.as_string()};
    }
    post.author_email = opt_string(obj, "author_email");
    post.title = opt_string(obj, "title");
    post.body_md = opt_string(obj, "body_md");
    post.created_at = opt_string(obj, "created_at");
    return post;
}

remote_photo_meta api_client::photo_meta(std::string_view node_id) {
    const auto res = send("GET", "/api/v1/nodes/" + std::string{node_id} + "/photo-meta", {}, "");
    check(res);
    const json::object obj = json::parse(res.body).as_object();
    remote_photo_meta meta;
    meta.taken_at = opt_string(obj, "taken_at");
    meta.make = opt_string(obj, "make");
    meta.model = opt_string(obj, "model");
    if (const auto& v = field(obj, "lat"); v.is_number()) {
        meta.lat = v.as_double();
    }
    if (const auto& v = field(obj, "lon"); v.is_number()) {
        meta.lon = v.as_double();
    }
    if (const auto& v = field(obj, "width"); v.is_int64()) {
        meta.width = static_cast<int>(v.as_int64());
    }
    if (const auto& v = field(obj, "height"); v.is_int64()) {
        meta.height = static_cast<int>(v.as_int64());
    }
    return meta;
}

bool api_client::chunk_exists(std::string_view hash_hex) {
    const auto res = send("HEAD", "/api/v1/chunks/" + std::string{hash_hex}, {}, "");
    if (res.status == 200) {
        return true;
    }
    if (res.status == 404) {
        return false;
    }
    check(res);
    return false;
}

std::vector<std::byte> api_client::thumbnail(std::string_view node_id, int size) {
    const auto res =
        send("GET", "/api/v1/nodes/" + std::string{node_id} + "/thumb?size=" + std::to_string(size),
             {}, "");
    check(res);
    return {reinterpret_cast<const std::byte*>(res.body.data()),
            reinterpret_cast<const std::byte*>(res.body.data()) + res.body.size()};
}

void api_client::put_chunk(std::string_view hash_hex, std::span<const std::byte> compressed) {
    std::map<std::string, std::string> headers;
    headers["X-Ether-Blake3"] = std::string{hash_hex};
    if (!token_.empty()) {
        headers["Authorization"] = "Bearer " + token_;
    }
    check(http_.post_bytes("/api/v1/chunks", compressed, "application/octet-stream", headers));
}

commit_outcome api_client::create_file(std::string_view space_id,
                                       const std::optional<std::string>& parent,
                                       std::string_view name,
                                       const std::vector<manifest_chunk>& chunks,
                                       std::uint64_t size) {
    json::object body{
        {"name", std::string{name}}, {"kind", "file"}, {"size", static_cast<std::int64_t>(size)}};
    if (parent.has_value()) {
        body["parent_id"] = std::string{*parent};
    }
    json::array manifest;
    for (const auto& chunk : chunks) {
        manifest.push_back(json::object{{"hash", chunk.hash_hex},
                                        {"size", static_cast<std::int64_t>(chunk.size)},
                                        {"offset", static_cast<std::int64_t>(chunk.offset)}});
    }
    body["chunks"] = std::move(manifest);
    const auto res =
        send_json("/api/v1/spaces/" + std::string{space_id} + "/nodes", json::serialize(body));
    check(res);
    const auto out = json::parse(res.body).as_object();
    commit_outcome result;
    result.node = parse_node(out.at("node").as_object());
    result.version_id = opt_string(out, "version_id");
    result.conflict_copied = out.find("conflict_copied") != out.end() &&
                             out.at("conflict_copied").is_bool() &&
                             out.at("conflict_copied").as_bool();
    return result;
}

commit_outcome api_client::new_version(std::string_view node_id, std::string_view base_version,
                                       const std::vector<manifest_chunk>& chunks,
                                       std::uint64_t size) {
    json::object body{{"size", static_cast<std::int64_t>(size)}};
    if (!base_version.empty()) {
        body["base_version"] = std::string{base_version};
    }
    json::array manifest;
    for (const auto& chunk : chunks) {
        manifest.push_back(json::object{{"hash", chunk.hash_hex},
                                        {"size", static_cast<std::int64_t>(chunk.size)},
                                        {"offset", static_cast<std::int64_t>(chunk.offset)}});
    }
    body["chunks"] = std::move(manifest);
    const auto res =
        send_json("/api/v1/nodes/" + std::string{node_id} + "/versions", json::serialize(body));
    check(res);
    const auto out = json::parse(res.body).as_object();
    commit_outcome result;
    result.node = parse_node(out.at("node").as_object());
    result.version_id = opt_string(out, "version_id");
    result.conflict_copied = out.find("conflict_copied") != out.end() &&
                             out.at("conflict_copied").is_bool() &&
                             out.at("conflict_copied").as_bool();
    return result;
}

remote_node api_client::mkdir(std::string_view space_id, const std::optional<std::string>& parent,
                              std::string_view name) {
    json::object body{{"name", std::string{name}}, {"kind", "dir"}};
    if (parent.has_value()) {
        body["parent_id"] = std::string{*parent};
    }
    const auto res =
        send_json("/api/v1/spaces/" + std::string{space_id} + "/nodes", json::serialize(body));
    check(res);
    return parse_node(json::parse(res.body).as_object());
}

void api_client::trash(std::string_view node_id) {
    check(send("DELETE", "/api/v1/nodes/" + std::string{node_id}, {}, ""));
}

commit_outcome api_client::upload_file(const std::filesystem::path& path, std::string_view space_id,
                                       const std::optional<std::string>& parent,
                                       const std::optional<std::string>& node_id,
                                       const std::optional<std::string>& base_version) {
    std::ifstream in{path, std::ios::binary};
    if (!in) {
        throw client_error(0, "Cannot open file", path.string());
    }
    store::chunker cutter{{64 * 1024, 128 * 1024, 512 * 1024}};
    std::vector<manifest_chunk> manifest;
    std::vector<std::byte> buffer(256 * 1024);
    std::uint64_t offset = 0;
    const auto upload_one = [&](std::vector<std::byte>& chunk) {
        const std::string hash_hex = store::hash_hex(chunk);
        if (!chunk_exists(hash_hex)) {
            api_client* self = this;
            self->put_chunk(hash_hex, store::zstd_compress(chunk, 3));
        }
        manifest.push_back(
            manifest_chunk{.hash_hex = hash_hex, .size = chunk.size(), .offset = offset});
        offset += chunk.size();
    };
    while (in) {
        in.read(reinterpret_cast<char*>(buffer.data()),
                static_cast<std::streamsize>(buffer.size()));
        const std::size_t got = static_cast<std::size_t>(in.gcount());
        if (got == 0) {
            break;
        }
        for (auto& chunk : cutter.consume({buffer.data(), got})) {
            upload_one(chunk);
        }
    }
    for (auto& chunk : cutter.flush()) {
        upload_one(chunk);
    }
    if (node_id.has_value()) {
        return new_version(*node_id, base_version.value_or(""), manifest, offset);
    }
    return create_file(space_id, parent, path.filename().string(), manifest, offset);
}

std::vector<remote_group> api_client::list_groups() {
    const auto res = send("GET", "/api/v1/groups", {}, "");
    check(res);
    std::vector<remote_group> out;
    for (const auto& value : json::parse(res.body).as_array()) {
        const auto& obj = value.as_object();
        remote_group group;
        group.id = opt_string(obj, "id");
        group.name = opt_string(obj, "name");
        group.owned = field(obj, "owned").is_bool() && field(obj, "owned").as_bool();
        if (const auto& count = field(obj, "members"); count.is_int64()) {
            group.members = count.as_int64();
        }
        out.push_back(std::move(group));
    }
    return out;
}

remote_group api_client::create_group(std::string_view name) {
    const json::object body{{"name", std::string{name}}};
    const auto res = send_json("/api/v1/groups", json::serialize(body));
    check(res);
    const auto obj = json::parse(res.body).as_object();
    remote_group group;
    group.id = opt_string(obj, "id");
    group.name = opt_string(obj, "name");
    group.owned = true;
    return group;
}

void api_client::delete_group(std::string_view group_id) {
    check(send("DELETE", "/api/v1/groups/" + std::string{group_id}, {}, ""));
}

std::vector<group_member> api_client::list_group_members(std::string_view group_id) {
    const auto res = send("GET", "/api/v1/groups/" + std::string{group_id} + "/members", {}, "");
    check(res);
    std::vector<group_member> out;
    for (const auto& value : json::parse(res.body).as_array()) {
        const auto& obj = value.as_object();
        out.push_back(
            group_member{.user_id = opt_string(obj, "user_id"), .email = opt_string(obj, "email")});
    }
    return out;
}

group_member api_client::add_group_member(std::string_view group_id, std::string_view email) {
    const json::object body{{"email", std::string{email}}};
    const auto res =
        send_json("/api/v1/groups/" + std::string{group_id} + "/members", json::serialize(body));
    check(res);
    const auto obj = json::parse(res.body).as_object();
    return group_member{.user_id = opt_string(obj, "user_id"), .email = std::string{email}};
}

void api_client::remove_group_member(std::string_view group_id, std::string_view user_id) {
    check(send("DELETE",
               "/api/v1/groups/" + std::string{group_id} + "/members/" + std::string{user_id}, {},
               ""));
}

std::string api_client::admin_get(std::string_view path) {
    const auto res = send("GET", std::string{path}, {}, "");
    check(res);
    return res.body;
}

std::string api_client::admin_send(std::string_view method, std::string_view path,
                                   std::string_view body_json) {
    http_response res;
    if (body_json.empty()) {
        res = send(std::string{method}, std::string{path}, {}, "");
    } else {
        const std::span<const std::byte> bytes{reinterpret_cast<const std::byte*>(body_json.data()),
                                               body_json.size()};
        res = send(std::string{method}, std::string{path}, bytes, "application/json");
    }
    check(res);
    return res.body;
}

} // namespace ether::client
