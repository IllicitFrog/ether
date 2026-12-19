#include "routes_detail.hpp"

#include <boost/json.hpp>
#include <boost/url.hpp>
#include <chrono>
#include <optional>
#include <string>

#include <spdlog/spdlog.h>

#include <ether/auth/http.hpp>
#include <ether/auth/password.hpp>
#include <ether/content/hash.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>
#include <ether/image/image.hpp>
#include <ether/sync/repo.hpp>
#include <ether/sync/scraper.hpp>

namespace ether::sync {

http::net::awaitable<json::object> resolve_handle_principal(db::pool& pool, fed::instance* fed,
                                                            const std::string& handle) {
    const auto at = handle.find('@');
    if (at == 0 || at + 1 == handle.size()) {
        throw http::http_error{http::status::bad_request, "Invalid handle",
                               "expected username or user@domain"};
    }
    const std::string username = at == std::string::npos ? handle : handle.substr(0, at);
    std::string domain = at == std::string::npos ? std::string{} : handle.substr(at + 1);
    // "alice@<our own domain>" is just alice — locals are addressed with
    // their server's domain everywhere on the wire.
    if (fed != nullptr && domain == fed->domain()) {
        domain.clear();
    }
    if (domain.empty()) {
        auto rows = co_await pool.query(
            "SELECT id::text, username, COALESCE(domain, '') FROM users "
            "WHERE username = $1 AND domain = '' AND NOT disabled AND deleted_at IS NULL",
            std::vector<std::optional<std::string>>{username});
        if (!rows.rows.empty()) {
            co_return json::object{{"id", *rows.rows[0].cells[0]},
                                   {"username", *rows.rows[0].cells[1]},
                                   {"domain", *rows.rows[0].cells[2]}};
        }
        throw http::http_error{http::status::not_found, "Unknown user",
                               "no account with that username exists on this instance"};
    }
    // Federated handle: resolve against the peer's directory and upsert the
    // shadow principal locally (with the remote ECDH public key) so the
    // normal flows work on its uuid unchanged.
    if (fed == nullptr || fed->domain().empty()) {
        throw http::http_error{http::status::service_unavailable, "Federation is off",
                               "set server.domain in ether.toml"};
    }
    const auto friend_ = fed->friend_by_domain(domain);
    if (!friend_.has_value()) {
        throw http::http_error{http::status::forbidden, "Not a friend",
                               "no pinned federation peer for " + domain};
    }
    auto executor = co_await net::this_coro::executor;
    const auto entry =
        co_await fed::call(executor, *fed, *friend_, "GET", "/federation/v1/directory/" + username);
    const std::string public_key{entry.as_object().at("public_key").as_string()};
    // A key the browser cannot base64-decode turns into a cryptic
    // client-side InvalidCharacterError minutes later — reject it here.
    if (public_key.empty() || public_key.size() > 512 ||
        public_key.find_first_not_of(
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=") !=
            std::string::npos) {
        throw http::http_error{http::status::bad_gateway, "Bad remote key",
                               "the friend returned an unusable public key for " + handle};
    }
    auto shadow = co_await pool.query(
        "INSERT INTO users (username, domain, pass_hash) VALUES ($1, $2, "
        "'!fed-shadow') ON CONFLICT (username, domain) DO UPDATE SET username = $1 "
        "RETURNING id::text, username, domain",
        std::vector<std::optional<std::string>>{username, domain});
    const std::string user_id{*shadow.rows[0].cells[0]};
    co_await pool.query("INSERT INTO chat_identities (user_id, public_key) VALUES ($1::uuid, $2) "
                        "ON CONFLICT (user_id) DO UPDATE SET public_key = $2",
                        std::vector<std::optional<std::string>>{user_id, public_key});
    co_return json::object{{"id", user_id},
                           {"username", *shadow.rows[0].cells[1]},
                           {"domain", *shadow.rows[0].cells[2]}};
}

std::optional<std::string> query_param(const request& req, std::string_view key) {
    const auto parsed = boost::urls::parse_origin_form(req.target());
    if (!parsed.has_value()) {
        return std::nullopt;
    }
    for (const auto& param : parsed->params()) {
        if (param.key == key) {
            return std::string{param.value.begin(), param.value.end()};
        }
    }
    return std::nullopt;
}

std::int64_t query_int(const request& req, std::string_view key, std::int64_t fallback) {
    const auto value = query_param(req, key);
    if (!value.has_value()) {
        return fallback;
    }
    try {
        return std::stoll(*value);
    } catch (const std::exception&) {
        throw http::http_error{http::status::bad_request, "Invalid query parameter",
                               std::string{key} + " must be an integer"};
    }
}

json::value space_json(const space_info& space) {
    return json::object{{"id", space.id},        {"name", space.name},
                        {"kind", space.kind},    {"retention_versions", space.retention_versions},
                        {"seq", space.seq},      {"created_at", space.created_at},
                        {"notify", space.notify}};
}

json::value node_json(const node_info& node) {
    json::object out{{"id", node.id},
                     {"space_id", node.space_id},
                     {"name", node.name},
                     {"is_dir", node.is_dir},
                     {"size", node.size},
                     {"trashed", node.trashed},
                     {"created_at", node.created_at}};
    out["parent_id"] = node.parent_id.has_value() ? json::value{*node.parent_id} : json::value{};
    out["current_version_id"] =
        node.current_version_id.has_value() ? json::value{*node.current_version_id} : json::value{};
    return out;
}

json::value grant_json(const grant_info& grant) {
    json::object out{{"id", grant.id},
                     {"space_id", grant.space_id},
                     {"principal_type", grant.principal_type},
                     {"principal_id", grant.principal_id},
                     {"principal_name", grant.principal_name},
                     {"role", grant.role},
                     {"granted_by", grant.granted_by},
                     {"created_at", grant.created_at}};
    out["node_id"] = grant.node_id.has_value() ? json::value{*grant.node_id} : json::value{};
    return out;
}

json::value shared_json(const shared_entry& entry) {
    json::object out{{"grant_id", entry.grant_id},
                     {"space_id", entry.space_id},
                     {"space_name", entry.space_name},
                     {"space_kind", entry.space_kind},
                     {"node_name", entry.node_name},
                     {"is_dir", entry.is_dir},
                     {"size", entry.size},
                     {"role", entry.role},
                     {"owner_username", entry.owner_username},
                     {"notify", entry.notify}};
    out["group_name"] =
        entry.group_name.has_value() ? json::value{*entry.group_name} : json::value{};
    out["node_id"] = entry.node_id.has_value() ? json::value{*entry.node_id} : json::value{};
    return out;
}

json::value entry_json(const journal_entry& entry) {
    json::object out{{"seq", entry.seq},   {"node_id", entry.node_id}, {"kind", entry.kind},
                     {"name", entry.name}, {"is_dir", entry.is_dir},   {"size", entry.size},
                     {"ts", entry.ts}};
    out["parent_id"] = entry.parent_id.has_value() ? json::value{*entry.parent_id} : json::value{};
    out["version_id"] =
        entry.version_id.has_value() ? json::value{*entry.version_id} : json::value{};
    return out;
}

std::vector<manifest_chunk> parse_manifest(const json::object& body, std::uint64_t& size) {
    const auto* chunks = body.if_contains("chunks");
    if (chunks == nullptr || !chunks->is_array()) {
        throw http::http_error{http::status::bad_request, "Invalid manifest",
                               "expected a chunks array"};
    }
    if (const auto declared = body.if_contains("size");
        declared == nullptr || !declared->is_int64()) {
        throw http::http_error{http::status::bad_request, "Invalid manifest",
                               "expected an integer size"};
    } else {
        size = static_cast<std::uint64_t>(declared->get_int64());
    }
    std::vector<manifest_chunk> out;
    for (const auto& chunk : chunks->as_array()) {
        if (!chunk.is_object()) {
            throw http::http_error{http::status::bad_request, "Invalid manifest"};
        }
        const auto& obj = chunk.as_object();
        out.push_back(
            manifest_chunk{.hash_hex = http::require_string(obj, "hash"),
                           .size = static_cast<std::uint64_t>(obj.at("size").as_int64()),
                           .offset = static_cast<std::uint64_t>(obj.at("offset").as_int64())});
    }
    return out;
}

// Content types for the download/media route; unknown extensions stay
// generic (browsers download instead of playing).
std::string_view content_mime(std::string_view name) {
    static constexpr std::pair<std::string_view, std::string_view> kTypes[] = {
        {".mp4", "video/mp4"},       {".m4v", "video/mp4"},        {".webm", "video/webm"},
        {".mov", "video/quicktime"}, {".mkv", "video/x-matroska"}, {".jpg", "image/jpeg"},
        {".jpeg", "image/jpeg"},     {".png", "image/png"},        {".gif", "image/gif"},
        {".webp", "image/webp"},     {".bmp", "image/bmp"},        {".pdf", "application/pdf"},
        {".txt", "text/plain"},      {".md", "text/markdown"},
    };
    for (const auto& [ext, type] : kTypes) {
        if (name.size() >= ext.size() && name.substr(name.size() - ext.size()) == ext) {
            return type;
        }
    }
    return "application/octet-stream";
}

constexpr std::int64_t kMaxImageBytes = 32 * 1024 * 1024;

// Extracts EXIF for files committed into gallery spaces. Uploads never fail
// because of indexing problems — a bad image just gets no metadata row.
http::net::awaitable<void> index_photo_meta(db::pool& pool, store::store& storage,
                                            const auth::user& actor, const std::string& space_id,
                                            const node_info& node) {
    if (node.is_dir || node.size > kMaxImageBytes || !node.current_version_id.has_value() ||
        !image::image_extension(node.name)) {
        co_return;
    }
    try {
        const auto content = co_await node_content(pool, storage, actor, node.id);
        const auto meta = image::extract_meta(content);
        if (meta.has_value()) {
            co_await upsert_photo_meta(pool, node.id, space_id, *meta);
        }
    } catch (const std::exception& err) {
        spdlog::warn("photo indexing failed for {}: {}", node.name, err.what());
    }
    co_return;
}

json::value post_json(const board_post& post) {
    json::object out{{"id", post.id},
                     {"author", post.author},
                     {"title", post.title},
                     {"body", post.body},
                     {"created_at", post.created_at},
                     {"can_delete", post.can_delete},
                     {"can_edit", post.can_edit},
                     {"can_pin", post.can_pin},
                     {"can_lock", post.can_lock},
                     {"can_move", post.can_move}};
    out["cover_node_id"] =
        post.cover_node_id.has_value() ? json::value{*post.cover_node_id} : json::value{};
    out["parent_id"] = post.parent_id.has_value() ? json::value{*post.parent_id} : json::value{};
    out["edited_at"] = post.edited_at.has_value() ? json::value{*post.edited_at} : json::value{};
    out["pinned_at"] = post.pinned_at.has_value() ? json::value{*post.pinned_at} : json::value{};
    out["category_id"] =
        post.category_id.has_value() ? json::value{*post.category_id} : json::value{};
    out["locked_at"] = post.locked_at.has_value() ? json::value{*post.locked_at} : json::value{};
    return out;
}

// Streams a node's bytes chunk-by-chunk: the response costs one chunk of
// memory, not the file's size.
net::awaitable<response> streamed_content(db::pool& pool, store::store& storage,
                                          const node_info& node, std::string_view mime) {
    auto hashes = co_await content_hashes(pool, node);
    class store_source : public http::body_source {
      public:
        store_source(store::store& st, std::vector<std::string> hashes)
            : store_{st}, hashes_{std::move(hashes)} {}
        net::awaitable<std::optional<std::vector<std::byte>>> next() override {
            if (at_ == hashes_.size()) {
                co_return std::nullopt;
            }
            co_return co_await store_.get(hashes_[at_++]);
        }

      private:
        store::store& store_;
        std::vector<std::string> hashes_;
        std::size_t at_{0};
    };
    http::response_base head{http::status::ok, 11};
    head.set(http::field::content_type, mime);
    co_return response::streamed(std::move(head),
                                 std::make_unique<store_source>(storage, std::move(hashes)));
}

} // namespace ether::sync
