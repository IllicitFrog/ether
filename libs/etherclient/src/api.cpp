#include "ether/client/api.hpp"

#include <boost/json.hpp>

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

api_client::api_client(std::string host, std::string port)
    : http_(std::move(host), std::move(port)) {}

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
    for (const auto& value : json::parse(res.body).as_array()) {
        const auto& obj = value.as_object();
        remote_space space;
        space.id = opt_string(obj, "id");
        space.name = opt_string(obj, "name");
        if (const auto& seq = field(obj, "seq"); seq.is_int64()) {
            space.seq = seq.as_int64();
        }
        out.push_back(std::move(space));
    }
    return out;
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

} // namespace ether::client
