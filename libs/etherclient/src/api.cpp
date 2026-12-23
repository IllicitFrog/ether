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
    : host_(std::move(host)), port_(std::move(port)), tls_(tls), verify_(verify),
      http_(host_, port_, tls_, verify_) {}

api_client api_client::sibling() const {
    api_client out{host_, port_, tls_, verify_};
    out.token_ = token_;
    out.username_ = username_;
    out.http_.set_pinned_cert(http_.pinned_cert());
    return out;
}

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

void api_client::register_account(std::string_view username, std::string_view password) {
    const json::object body{{"username", std::string{username}},
                            {"password", std::string{password}}};
    const auto res = send_json("/api/v1/auth/register", json::serialize(body));
    if (res.status == 409) {
        return; // already registered: sign in instead
    }
    check(res);
}

void api_client::login(std::string_view username, std::string_view password) {
    const json::object body{{"username", std::string{username}},
                            {"password", std::string{password}}};
    const auto res = send_json("/api/v1/auth/login", json::serialize(body));
    check(res);
    const auto out = json::parse(res.body).as_object();
    token_ = opt_string(out, "token");
    const auto* user = out.find("user");
    if (user != out.end() && user->value().is_object()) {
        username_ = opt_string(user->value().as_object(), "username");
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

std::vector<remote_change> api_client::pull_changes(std::string_view space_id, std::int64_t cursor,
                                                    std::int64_t limit) {
    const auto res = send("GET",
                          "/api/v1/spaces/" + std::string{space_id} + "/changes?cursor=" +
                              std::to_string(cursor) + "&limit=" + std::to_string(limit),
                          {}, "");
    check(res);
    std::vector<remote_change> out;
    for (const auto& value : json::parse(res.body).as_array()) {
        const auto& o = value.as_object();
        remote_change change;
        change.seq = o.at("seq").as_int64();
        change.node_id = std::string{o.at("node_id").as_string()};
        change.kind = std::string{o.at("kind").as_string()};
        change.name = std::string{o.at("name").as_string()};
        if (const auto* parent = o.if_contains("parent_id");
            parent != nullptr && parent->is_string()) {
            change.parent_id = std::string{parent->get_string()};
        }
        if (const auto* version = o.if_contains("version_id");
            version != nullptr && version->is_string()) {
            change.version_id = std::string{version->get_string()};
        }
        change.is_dir = o.at("is_dir").as_bool();
        change.size = o.at("size").as_int64();
        out.push_back(std::move(change));
    }
    return out;
}

void api_client::download_to(std::string_view node_id, const body_sink& sink) {
    std::map<std::string, std::string> headers;
    if (!token_.empty()) {
        headers["Authorization"] = "Bearer " + token_;
    }
    // check() runs on the header phase, so a non-2xx (missing node, auth,
    // quota) rejects before any body byte reaches the sink.
    http_.request_stream(
        "GET", "/api/v1/nodes/" + std::string{node_id} + "/content", {}, "", headers,
        [](const http_response& res) { check(res); }, sink);
}

std::string api_client::server_version() {
    const auto res = send("GET", "/api/v1/version", {}, "");
    check(res);
    return std::string{json::parse(res.body).as_object().at("version").as_string()};
}

void api_client::put_chunk(std::string_view hash_hex, std::span<const std::byte> compressed) {
    std::map<std::string, std::string> headers;
    headers["X-Ether-Blake3"] = std::string{hash_hex};
    if (!token_.empty()) {
        headers["Authorization"] = "Bearer " + token_;
    }
    check(http_.post_bytes("/api/v1/chunks", compressed, "application/octet-stream", headers));
}

std::vector<std::string> api_client::missing_chunks(std::span<const std::string> hash_hex) {
    if (hash_hex.empty()) {
        return {};
    }
    json::array hashes;
    for (const auto& hash : hash_hex) {
        hashes.emplace_back(hash);
    }
    const auto res = send_json("/api/v1/chunks/exists",
                               json::serialize(json::object{{"hashes", std::move(hashes)}}));
    check(res);
    const auto obj = json::parse(res.body).as_object();
    std::vector<std::string> missing;
    const auto& arr = obj.at("missing").as_array();
    missing.reserve(arr.size());
    for (const auto& hash : arr) {
        missing.emplace_back(std::string{hash.as_string()});
    }
    return missing;
}

void api_client::put_chunks_batch(
    std::span<const std::pair<std::string, std::vector<std::byte>>> chunks) {
    std::vector<std::byte> body;
    std::size_t total = 0;
    for (const auto& chunk : chunks) {
        total += 4 + 32 + chunk.second.size();
    }
    body.reserve(total);
    const auto put_u32_le = [&body](std::uint32_t value) {
        body.push_back(static_cast<std::byte>(value & 0xffu));
        body.push_back(static_cast<std::byte>((value >> 8) & 0xffu));
        body.push_back(static_cast<std::byte>((value >> 16) & 0xffu));
        body.push_back(static_cast<std::byte>((value >> 24) & 0xffu));
    };
    for (const auto& [hash, compressed] : chunks) {
        put_u32_le(static_cast<std::uint32_t>(compressed.size()));
        const auto digest = store::from_hex(hash);
        body.insert(body.end(), digest.begin(), digest.end());
        body.insert(body.end(), compressed.begin(), compressed.end());
    }
    std::map<std::string, std::string> headers;
    if (!token_.empty()) {
        headers["Authorization"] = "Bearer " + token_;
    }
    check(http_.post_bytes("/api/v1/chunks/batch", body, "application/octet-stream", headers));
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

// ---- disaster recovery ------------------------------------------------------

http_response api_client::admin_raw(std::string_view method, std::string_view target,
                                    std::span<const std::byte> body, std::string_view content_type,
                                    std::chrono::seconds budget) {
    std::map<std::string, std::string> headers;
    if (!token_.empty()) {
        headers["Authorization"] = "Bearer " + token_;
    }
    return http_.request_for(method, target, body, content_type, headers, budget);
}

std::vector<std::byte> body_bytes(const http_response& res) {
    return {reinterpret_cast<const std::byte*>(res.body.data()),
            reinterpret_cast<const std::byte*>(res.body.data()) + res.body.size()};
}

api_client::manifest_page api_client::admin_store_manifest(const std::optional<std::string>& after,
                                                           std::uint64_t limit) {
    std::string target = "/api/v1/admin/store/manifest?limit=" + std::to_string(limit);
    if (after.has_value()) {
        target += "&after=" + *after;
    }
    const auto res = admin_raw("GET", target, {}, "");
    check(res);
    const auto obj = json::parse(res.body).as_object();
    manifest_page out;
    for (const auto& hash : obj.at("hashes").as_array()) {
        out.hashes.emplace_back(std::string{hash.as_string()});
    }
    if (obj.at("next").is_string()) {
        out.next = std::string{obj.at("next").as_string()};
    }
    return out;
}

std::vector<std::byte> api_client::admin_store_object(std::string_view hash) {
    const auto res = admin_raw("GET", "/api/v1/admin/store/objects/" + std::string{hash}, {}, "");
    check(res);
    return body_bytes(res);
}

std::vector<std::byte> api_client::admin_store_key() {
    const auto res = admin_raw("GET", "/api/v1/admin/store/key", {}, "");
    check(res);
    return body_bytes(res);
}

std::vector<std::byte> api_client::admin_db_dump() {
    const auto res =
        admin_raw("POST", "/api/v1/admin/backup/db", {}, "", std::chrono::seconds{3600});
    check(res);
    return body_bytes(res);
}

void api_client::admin_restore_put_object(std::string_view hash, std::span<const std::byte> bytes) {
    check(admin_raw("PUT", "/api/v1/admin/store/objects/" + std::string{hash}, bytes,
                    "application/octet-stream"));
}

void api_client::admin_restore_put_db_piece(unsigned seq, std::span<const std::byte> bytes) {
    check(admin_raw("PUT", "/api/v1/admin/restore/db/" + std::to_string(seq), bytes,
                    "application/octet-stream"));
}

void api_client::admin_restore_put_key(std::span<const std::byte> bytes) {
    check(admin_raw("PUT", "/api/v1/admin/restore/key", bytes, "application/octet-stream"));
}

std::string api_client::admin_restore_finalize(std::uint64_t dump_size,
                                               std::string_view dump_blake3,
                                               std::uint64_t objects) {
    const auto res = admin_raw("POST", "/api/v1/admin/restore/finalize",
                               store::as_bytes(json::serialize(
                                   json::object{{"dump_size", static_cast<std::int64_t>(dump_size)},
                                                {"dump_blake3", std::string{dump_blake3}},
                                                {"objects", static_cast<std::int64_t>(objects)}})),
                               "application/json");
    check(res);
    return res.body;
}

std::string api_client::admin_restore_status() {
    const auto res = admin_raw("GET", "/api/v1/admin/restore/status", {}, "");
    check(res);
    return res.body;
}

std::string admin_restore_status();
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
        // No HEAD probe: the POST is idempotent server-side (verified ingest,
        // ON CONFLICT DO NOTHING), so one request per chunk beats two.
        put_chunk(hash_hex, store::zstd_compress(chunk, 3));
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

void api_client::set_presence(std::string_view status) {
    const json::object body{{"status", std::string{status}}};
    const auto res = send_json("/api/v1/presence", json::serialize(body));
    check(res);
}

std::vector<notification> api_client::notifications() {
    const auto res = send("GET", "/api/v1/notifications", {}, "");
    check(res);
    std::vector<notification> out;
    for (const auto& item : json::parse(res.body).as_array()) {
        const auto obj = item.as_object();
        notification note;
        note.id = opt_string(obj, "id");
        note.kind = opt_string(obj, "kind");
        note.title = opt_string(obj, "title");
        note.body = opt_string(obj, "body");
        note.link = opt_string(obj, "link");
        note.unread = field(obj, "unread").is_bool() && field(obj, "unread").as_bool();
        note.created_at = opt_string(obj, "created_at");
        out.push_back(std::move(note));
    }
    return out;
}

void api_client::delete_notification(std::string_view id) {
    const auto res = send("DELETE", "/api/v1/notifications/" + std::string{id}, {}, "");
    check(res);
}

std::optional<vault_meta> api_client::vault() {
    const auto res = send("GET", "/api/v1/vault", {}, "");
    if (res.status == 404) {
        return std::nullopt;
    }
    check(res);
    const auto obj = json::parse(res.body).as_object();
    struct vault_meta meta; // the member name shadows the struct in this scope
    meta.id = opt_string(obj, "id");
    meta.name = opt_string(obj, "name");
    meta.kdf = opt_string(obj, "kdf");
    meta.salt = opt_string(obj, "salt");
    if (const auto& iterations = field(obj, "iterations"); iterations.is_int64()) {
        meta.iterations = iterations.as_int64();
    }
    meta.check_blob = opt_string(obj, "check_blob");
    return meta;
}

api_client::vault_item_created
api_client::create_vault_item(std::string_view blob, std::string_view iv,
                              const std::optional<std::string>& folder_id) {
    json::object body{{"blob", blob}, {"iv", iv}};
    if (folder_id.has_value() && !folder_id->empty()) {
        body["folder_id"] = *folder_id;
    }
    const auto res = send_json("/api/v1/vault/items", json::serialize(body));
    check(res);
    return vault_item_created{.id = opt_string(json::parse(res.body).as_object(), "id")};
}

std::vector<api_client::vault_item> api_client::vault_items() {
    const auto res = send("GET", "/api/v1/vault/items", {}, "");
    check(res);
    std::vector<vault_item> out;
    for (const auto& item : json::parse(res.body).as_array()) {
        const auto obj = item.as_object();
        out.push_back(vault_item{.id = opt_string(obj, "id"),
                                 .blob = opt_string(obj, "blob"),
                                 .iv = opt_string(obj, "iv"),
                                 .folder_id = opt_string(obj, "folder_id")});
    }
    return out;
}

void api_client::move_vault_item(std::string_view id, std::string_view blob, std::string_view iv,
                                 const std::optional<std::string>& folder_id) {
    const json::object body{{"blob", blob},
                            {"iv", iv},
                            {"folder_id", folder_id ? json::value{*folder_id} : json::value{}}};
    const std::string text = json::serialize(body);
    const std::span<const std::byte> bytes{reinterpret_cast<const std::byte*>(text.data()),
                                           text.size()};
    const auto res =
        send("PUT", "/api/v1/vault/items/" + std::string{id}, bytes, "application/json");
    check(res);
}

void api_client::delete_vault_item(std::string_view id) {
    const auto res = send("DELETE", "/api/v1/vault/items/" + std::string{id}, {}, "");
    check(res);
}

std::vector<vault_folder> api_client::vault_folders() {
    const auto res = send("GET", "/api/v1/vault/folders", {}, "");
    check(res);
    std::vector<vault_folder> out;
    for (const auto& item : json::parse(res.body).as_array()) {
        const auto obj = item.as_object();
        vault_folder folder;
        folder.id = opt_string(obj, "id");
        folder.name_blob = opt_string(obj, "name_blob");
        folder.name_iv = opt_string(obj, "name_iv");
        if (const auto& pos = field(obj, "position"); pos.is_string()) {
            folder.position = std::stoll(std::string{pos.as_string()});
        }
        out.push_back(std::move(folder));
    }
    return out;
}

std::string api_client::create_vault_folder(std::string_view name_blob, std::string_view name_iv) {
    const json::object body{{"name_blob", name_blob}, {"name_iv", name_iv}};
    const auto res = send_json("/api/v1/vault/folders", json::serialize(body));
    check(res);
    return opt_string(json::parse(res.body).as_object(), "id");
}

void api_client::rename_vault_folder(std::string_view id, std::string_view name_blob,
                                     std::string_view name_iv) {
    const json::object body{{"name_blob", name_blob}, {"name_iv", name_iv}};
    const std::string text = json::serialize(body);
    const std::span<const std::byte> bytes{reinterpret_cast<const std::byte*>(text.data()),
                                           text.size()};
    const auto res =
        send("PUT", "/api/v1/vault/folders/" + std::string{id}, bytes, "application/json");
    check(res);
}

void api_client::delete_vault_folder(std::string_view id) {
    const auto res = send("DELETE", "/api/v1/vault/folders/" + std::string{id}, {}, "");
    check(res);
}

std::string api_client::me_id() {
    const auto res = send("GET", "/api/v1/me", {}, "");
    check(res);
    return opt_string(json::parse(res.body).as_object(), "id");
}

std::optional<chat_identity_row> api_client::chat_identity() {
    const auto res = send("GET", "/api/v1/chat/identity", {}, "");
    if (res.status == 404) {
        return std::nullopt;
    }
    check(res);
    const auto obj = json::parse(res.body).as_object();
    return chat_identity_row{.public_key = opt_string(obj, "public_key"),
                             .blob = opt_string(obj, "blob"),
                             .iv = opt_string(obj, "iv")};
}

void api_client::put_chat_identity(const std::string& public_key, const std::string& blob,
                                   const std::string& iv) {
    const json::object body{{"public_key", public_key}, {"blob", blob}, {"iv", iv}};
    const auto res = send_json("/api/v1/chat/identity", json::serialize(body));
    check(res);
}

std::vector<chat_conversation> api_client::list_conversations() {
    const auto res = send("GET", "/api/v1/messages", {}, "");
    check(res);
    std::vector<chat_conversation> out;
    for (const auto& value : json::parse(res.body).as_array()) {
        const auto obj = value.as_object();
        chat_conversation convo;
        convo.id = opt_string(obj, "id");
        convo.kind = opt_string(obj, "kind");
        convo.title = opt_string(obj, "title");
        if (const auto& unread = field(obj, "unread"); unread.is_int64()) {
            convo.unread = unread.as_int64();
        }
        if (const auto* members = obj.if_contains("members");
            members != nullptr && members->is_array()) {
            for (const auto& m : members->as_array()) {
                const auto mo = m.as_object();
                convo.members.push_back(chat_member{.id = opt_string(mo, "id"),
                                                    .username = opt_string(mo, "username")});
            }
        }
        out.push_back(std::move(convo));
    }
    return out;
}

std::vector<chat_message> api_client::conversation_messages(std::string_view cid) {
    const auto res = send("GET", "/api/v1/messages/" + std::string{cid}, {}, "");
    check(res);
    std::vector<chat_message> out;
    for (const auto& value : json::parse(res.body).as_array()) {
        const auto obj = value.as_object();
        chat_message message;
        message.id = opt_string(obj, "id");
        message.sender_id = opt_string(obj, "sender_id");
        message.sender_username = opt_string(obj, "sender_username");
        message.body = opt_string(obj, "body");
        message.iv = opt_string(obj, "iv");
        message.created_at = opt_string(obj, "created_at");
        if (const auto* gen = obj.if_contains("key_generation");
            gen != nullptr && gen->is_number()) {
            message.key_generation = static_cast<int>(gen->as_int64());
        }
        out.push_back(std::move(message));
    }
    return out;
}

std::vector<chat_member_key> api_client::conversation_member_keys(std::string_view cid) {
    const auto res =
        send("GET", "/api/v1/conversations/" + std::string{cid} + "/member-keys", {}, "");
    check(res);
    std::vector<chat_member_key> out;
    for (const auto& value : json::parse(res.body).as_array()) {
        const auto obj = value.as_object();
        out.push_back(chat_member_key{.user_id = opt_string(obj, "user_id"),
                                      .username = opt_string(obj, "username"),
                                      .public_key = opt_string(obj, "public_key")});
    }
    return out;
}

std::vector<chat_key_bag> api_client::conversation_key_bags(std::string_view cid) {
    const auto res = send("GET", "/api/v1/conversations/" + std::string{cid} + "/keys", {}, "");
    check(res);
    std::vector<chat_key_bag> out;
    for (const auto& value : json::parse(res.body).as_array()) {
        const auto obj = value.as_object();
        chat_key_bag bag{.user_id = opt_string(obj, "user_id"),
                         .wrapped_by = opt_string(obj, "wrapped_by"),
                         .wrapped_by_key = opt_string(obj, "wrapped_by_key"),
                         .blob = opt_string(obj, "blob"),
                         .iv = opt_string(obj, "iv")};
        if (const auto* gen = obj.if_contains("generation"); gen != nullptr && gen->is_number()) {
            bag.generation = static_cast<int>(gen->as_int64());
        }
        out.push_back(std::move(bag));
    }
    return out;
}

int api_client::put_conversation_key_bags(std::string_view cid,
                                          const std::vector<chat_key_bag>& bags) {
    json::array arr;
    for (const auto& bag : bags) {
        arr.push_back(json::object{{"user_id", bag.user_id},
                                   {"wrapped_by", bag.wrapped_by},
                                   {"blob", bag.blob},
                                   {"iv", bag.iv}});
    }
    const json::object body{{"bags", std::move(arr)}};
    const std::string text = json::serialize(body);
    const std::span<const std::byte> bytes{reinterpret_cast<const std::byte*>(text.data()),
                                           text.size()};
    const auto res = send("PUT", "/api/v1/conversations/" + std::string{cid} + "/keys", bytes,
                          "application/json");
    check(res);
    // The server numbers the era; callers cache the key under what it
    // assigned, not under an assumption.
    const auto obj = json::parse(res.body).as_object();
    return obj.contains("generation") && obj.at("generation").is_number()
               ? static_cast<int>(obj.at("generation").as_int64())
               : 0;
}

chat_message api_client::send_chat_message(std::string_view cid, std::string_view blob,
                                           std::string_view iv,
                                           const std::optional<int>& key_generation) {
    json::object body{{"body", std::string{blob}}, {"iv", std::string{iv}}};
    if (key_generation.has_value()) {
        body["key_generation"] = *key_generation;
    }
    const auto res = send_json("/api/v1/messages/" + std::string{cid}, json::serialize(body));
    check(res);
    const auto obj = json::parse(res.body).as_object();
    chat_message message;
    message.id = opt_string(obj, "id");
    message.sender_id = opt_string(obj, "sender_id");
    message.sender_username = opt_string(obj, "sender_username");
    message.body = opt_string(obj, "body");
    message.iv = opt_string(obj, "iv");
    message.created_at = opt_string(obj, "created_at");
    if (const auto* gen = obj.if_contains("key_generation"); gen != nullptr && gen->is_number()) {
        message.key_generation = static_cast<int>(gen->as_int64());
    }
    return message;
}

void api_client::mark_conversation_read(std::string_view cid) {
    const json::object body{};
    const auto res =
        send_json("/api/v1/messages/" + std::string{cid} + "/read", json::serialize(body));
    check(res);
}

std::vector<chat_person> api_client::list_chat_users() {
    const auto res = send("GET", "/api/v1/users?domain=", {}, "");
    check(res);
    std::vector<chat_person> out;
    for (const auto& item : json::parse(res.body).as_array()) {
        const auto obj = item.as_object();
        out.push_back(
            chat_person{.id = opt_string(obj, "id"), .handle = opt_string(obj, "username")});
    }
    return out;
}

chat_conversation api_client::create_conversation(const std::vector<std::string>& member_ids,
                                                  std::string_view title) {
    json::array ids;
    for (const auto& id : member_ids) {
        ids.push_back(json::string(id));
    }
    const json::object body{{"member_ids", std::move(ids)}, {"title", title}};
    const auto res = send_json("/api/v1/messages", json::serialize(body));
    check(res);
    const auto obj = json::parse(res.body).as_object();
    chat_conversation convo;
    convo.id = opt_string(obj, "id");
    convo.kind = opt_string(obj, "kind");
    convo.title = opt_string(obj, "title");
    if (const auto& members = field(obj, "members"); members.is_array()) {
        for (const auto& item : members.as_array()) {
            const auto m = item.as_object();
            convo.members.push_back(
                chat_member{.id = opt_string(m, "id"), .username = opt_string(m, "username")});
        }
    }
    return convo;
}

} // namespace ether::client
