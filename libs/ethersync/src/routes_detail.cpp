#include "routes_detail.hpp"

#include <algorithm>
#include <boost/asio/co_spawn.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/json.hpp>
#include <boost/url.hpp>
#include <chrono>
#include <cstdint>
#include <format>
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

namespace audio = ether::audio;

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
    // Federated handle: resolve against the peer's directory and upsert the shadow principal
    // locally (with the remote ECDH public key) so the normal flows work on its uuid unchanged.
    if (fed == nullptr || fed->domain().empty()) {
        throw http::http_error{http::status::service_unavailable, "Federation is off",
                               "set server.domain in ether.toml"};
    }
    const auto friend_ = fed->friend_by_domain(domain);
    if (!friend_.has_value()) {
        throw http::http_error{http::status::forbidden, "Not a friend",
                               "no pinned federation peer for " + domain};
    }
    // The username is interpolated into the signed request path: an unvalidated handle could
    // traverse to another endpoint on the peer (..%2Fstyle), acting as this server.
    const bool dial_safe =
        !username.empty() && username.size() <= 64 &&
        username.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456"
                                   "789._-") == std::string::npos;
    if (!dial_safe) {
        throw http::http_error{http::status::bad_request, "Invalid handle",
                               "expected a plain username (letters, digits, dot, dash, "
                               "underscore) before the @"};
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
    json::array groups;
    for (const auto& name : space.groups) {
        groups.emplace_back(name);
    }
    return json::object{{"id", space.id},         {"name", space.name},
                        {"kind", space.kind},     {"retention_versions", space.retention_versions},
                        {"seq", space.seq},       {"created_at", space.created_at},
                        {"notify", space.notify}, {"groups", std::move(groups)}};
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
        declared == nullptr || !declared->is_int64() || declared->get_int64() < 0) {
        throw http::http_error{http::status::bad_request, "Invalid manifest",
                               "expected a non-negative integer size"};
    } else {
        size = static_cast<std::uint64_t>(declared->get_int64());
    }
    std::vector<manifest_chunk> out;
    for (const auto& chunk : chunks->as_array()) {
        if (!chunk.is_object()) {
            throw http::http_error{http::status::bad_request, "Invalid manifest"};
        }
        const auto& obj = chunk.as_object();
        const auto int_field = [&obj](const char* name) {
            const auto& value = obj.at(name);
            if (!value.is_int64() || value.get_int64() < 0) {
                throw http::http_error{http::status::bad_request, "Invalid manifest",
                                       "chunk sizes and offsets must be non-negative"};
            }
            return static_cast<std::uint64_t>(value.get_int64());
        };
        const std::string hash_hex = http::require_string(obj, "hash");
        // Lowercase hex only: the store's compares are lowercase, and junk
        // would otherwise explode in decode(h, 'hex') as a 500.
        if (hash_hex.size() != 64 ||
            !std::all_of(hash_hex.begin(), hash_hex.end(), [](unsigned char c) {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
            })) {
            throw http::http_error{http::status::bad_request, "invalid chunk hash"};
        }
        out.push_back(manifest_chunk{
            .hash_hex = hash_hex, .size = int_field("size"), .offset = int_field("offset")});
    }
    return out;
}

// Content types for the download/media route; unknown extensions stay
// generic (browsers download instead of playing). Audio types matter for
// the player: <audio> refuses to play application/octet-stream sources.
std::string_view content_mime(std::string_view name) {
    static constexpr std::pair<std::string_view, std::string_view> kTypes[] = {
        {".mp4", "video/mp4"},       {".m4v", "video/mp4"},        {".webm", "video/webm"},
        {".mov", "video/quicktime"}, {".mkv", "video/x-matroska"}, {".mp3", "audio/mpeg"},
        {".m4a", "audio/mp4"},       {".m4b", "audio/mp4"},        {".aac", "audio/aac"},
        {".ogg", "audio/ogg"},       {".oga", "audio/ogg"},        {".opus", "audio/ogg"},
        {".wav", "audio/wav"},       {".flac", "audio/flac"},      {".weba", "audio/webm"},
        {".jpg", "image/jpeg"},      {".jpeg", "image/jpeg"},      {".png", "image/png"},
        {".gif", "image/gif"},       {".webp", "image/webp"},      {".bmp", "image/bmp"},
        {".pdf", "application/pdf"}, {".txt", "text/plain"},       {".md", "text/markdown"},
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
        // Decode + EXIF parse is CPU work on up to 32 MiB: hop to the worker
        // pool so the single-threaded io loop keeps serving other connections.
        const auto meta = co_await net::co_spawn(
            pool.worker_executor(),
            [&]() -> net::awaitable<std::optional<image::photo_meta>> {
                const auto content = co_await node_content(pool, storage, actor, node.id);
                co_return image::extract_meta(content);
            },
            net::use_awaitable);
        if (meta.has_value()) {
            co_await upsert_photo_meta(pool, node.id, space_id, *meta);
        }
    } catch (const std::exception& err) {
        spdlog::warn("photo indexing failed for {}: {}", node.name, err.what());
    }
    co_return;
}

// Extracts tags for files committed into audio spaces, same warn-and-continue
// contract as the photo indexer. webm/aac streams carry no tags; oversize
// files fall back to the browser's measured duration instead of loading their
// whole content into memory for a title.
constexpr std::int64_t kMaxAudioIndexBytes = 128 * 1024 * 1024;

bool audio_tag_extension(std::string_view name) {
    static constexpr std::string_view kTaggedExts[] = {".mp3", ".m4a",  ".m4b", ".ogg",
                                                       ".oga", ".opus", ".wav", ".flac"};
    for (const auto ext : kTaggedExts) {
        if (name.size() >= ext.size() && name.substr(name.size() - ext.size()) == ext) {
            return true;
        }
    }
    return false;
}

http::net::awaitable<void> index_audio_meta(db::pool& pool, store::store& storage,
                                            const auth::user& actor, const std::string& space_id,
                                            const node_info& node) {
    if (node.is_dir || node.size > kMaxAudioIndexBytes || !node.current_version_id.has_value() ||
        !audio_tag_extension(node.name)) {
        co_return;
    }
    try {
        // TagLib parse is CPU work on up to 128 MiB: hop to the worker pool
        // so the single-threaded io loop keeps serving other connections.
        const auto meta = co_await net::co_spawn(
            pool.worker_executor(),
            [&]() -> net::awaitable<std::optional<audio::audio_meta_data>> {
                const auto content = co_await node_content(pool, storage, actor, node.id);
                co_return audio::extract_meta(content);
            },
            net::use_awaitable);
        if (meta.has_value()) {
            co_await upsert_audio_meta(pool, node.id, space_id, *meta);
        }
    } catch (const std::exception& err) {
        spdlog::warn("audio indexing failed for {}: {}", node.name, err.what());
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
// memory, not the file's size. With a Range request, only the asked-for
// slice streams — audio/video elements seek by re-requesting ranges, and a
// full re-download per seek is a non-starter. WOPI keeps the plain form.
struct content_chunk {
    std::string hash;
    std::uint64_t offset{0};
    std::uint64_t size{0};
};

net::awaitable<std::vector<content_chunk>> content_layout(db::pool& pool, const node_info& node) {
    if (node.is_dir || !node.current_version_id.has_value()) {
        throw http::http_error{http::status::conflict, "No content",
                               "directories and empty nodes have no content"};
    }
    auto rows =
        co_await pool.query("SELECT encode(chunk_id, 'hex'), plain_offset, size FROM chunk_refs "
                            "WHERE version_id = $1::uuid ORDER BY idx",
                            {*node.current_version_id});
    std::vector<content_chunk> out;
    out.reserve(rows.rows.size());
    for (const auto& row : rows.rows) {
        out.push_back(content_chunk{.hash = *row.cells[0],
                                    .offset = static_cast<std::uint64_t>(std::stoll(*row.cells[1])),
                                    .size = static_cast<std::uint64_t>(std::stoll(*row.cells[2]))});
    }
    co_return out;
}

struct range_request {
    enum kind_t { full, slice, unsatisfiable } kind{full};
    std::uint64_t start{0};
    std::uint64_t end{0}; // inclusive; valid when kind == slice
};

// One byte-range only: multi-range and malformed headers fall back to the
// full body (RFC 7233 says a server MAY ignore them, and no media element
// sends more than one).
range_request parse_range_header(const request& req, std::uint64_t total) {
    range_request out;
    const std::string header{req[http::field::range]};
    if (header.empty() || !header.starts_with("bytes=")) {
        return out;
    }
    const std::string spec = header.substr(6);
    const auto dash = spec.find('-');
    if (dash == std::string::npos || spec.find(',') != std::string::npos) {
        return out;
    }
    const std::string first = spec.substr(0, dash);
    const std::string second = spec.substr(dash + 1);
    auto digits = [](const std::string& s) {
        return !s.empty() &&
               std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
    };
    if (first.empty() && second.empty()) {
        return out; // "bytes=-": malformed, ignored
    }
    out.kind = range_request::unsatisfiable; // any real spec beyond this point is a range ask
    if (total == 0) {
        return out;
    }
    try {
        if (first.empty()) {
            // Suffix form: the last N bytes; a suffix longer than the
            // representation yields the whole representation (RFC 7233).
            if (!digits(second)) {
                out.kind = range_request::full;
                return out;
            }
            const std::uint64_t n = std::stoull(second);
            if (n == 0) {
                return out; // unsatisfiable
            }
            out.start = total >= n ? total - n : 0;
            out.end = total - 1;
        } else {
            if (!digits(first)) {
                out.kind = range_request::full;
                return out;
            }
            out.start = std::stoull(first);
            if (out.start >= total) {
                return out; // unsatisfiable
            }
            out.end = second.empty() || !digits(second)
                          ? total - 1
                          : std::min<std::uint64_t>(std::stoull(second), total - 1);
        }
        if (out.end < out.start) {
            out.end = total - 1;
        }
        out.kind = range_request::slice;
    } catch (const std::exception&) {
        out = range_request{}; // overflow or garbage: serve the whole file
    }
    return out;
}

net::awaitable<response> streamed_node_content(db::pool& pool, store::store& storage,
                                               const node_info& node, std::string_view mime,
                                               const request* req, std::string_view download_name) {
    const auto chunks = co_await content_layout(pool, node);
    const std::uint64_t total = static_cast<std::uint64_t>(std::max<std::int64_t>(node.size, 0));
    const range_request range = req != nullptr ? parse_range_header(*req, total) : range_request{};
    if (range.kind == range_request::unsatisfiable) {
        auto res = http::make_problem(http::status::range_not_satisfiable, "Range not satisfiable",
                                      "the requested range lies beyond the file's size");
        res.set(http::field::content_range, std::format("bytes */{}", total));
        co_return res;
    }
    std::string disposition;
    if (!download_name.empty()) {
        // The browser downloads without rendering — the deterministic answer
        // to engines that preview displayable types despite download intents.
        disposition = "attachment; filename=\"";
        for (const char c : download_name) {
            disposition += c == '"' || c == '\\' || static_cast<unsigned char>(c) < 0x20 ? '_' : c;
        }
        disposition += '"';
    }
    const std::uint64_t start = range.kind == range_request::slice ? range.start : 0;
    const std::uint64_t end =
        range.kind == range_request::slice ? range.end : (total > 0 ? total - 1 : 0);
    class store_source : public http::body_source {
      public:
        store_source(store::store& st, std::vector<content_chunk> chunks, std::uint64_t start,
                     std::uint64_t end)
            : store_{st}, chunks_{std::move(chunks)}, cursor_{start}, end_{end} {}
        net::awaitable<std::optional<std::vector<std::byte>>> next() override {
            while (at_ < chunks_.size() && cursor_ <= end_) {
                const auto& chunk = chunks_[at_];
                if (chunk.offset + chunk.size <= cursor_) {
                    ++at_; // whole chunk below the slice
                    continue;
                }
                auto bytes = co_await store_.get(chunk.hash);
                const std::uint64_t from = cursor_ - chunk.offset;
                const std::uint64_t to =
                    std::min<std::uint64_t>(end_, chunk.offset + chunk.size - 1) - chunk.offset;
                cursor_ = chunk.offset + to + 1;
                ++at_;
                co_return std::vector<std::byte>{bytes.begin() + static_cast<std::ptrdiff_t>(from),
                                                 bytes.begin() +
                                                     static_cast<std::ptrdiff_t>(to + 1)};
            }
            co_return std::nullopt;
        }

      private:
        store::store& store_;
        std::vector<content_chunk> chunks_;
        std::size_t at_{0};
        std::uint64_t cursor_;
        std::uint64_t end_;
    };
    http::response_base head{
        range.kind == range_request::slice ? http::status::partial_content : http::status::ok, 11};
    head.set(http::field::content_type, mime);
    head.set(http::field::accept_ranges, "bytes");
    if (!disposition.empty()) {
        head.set(http::field::content_disposition, disposition);
    }
    if (range.kind == range_request::slice) {
        head.set(http::field::content_range, std::format("bytes {}-{}/{}", start, end, total));
    }
    co_return response::streamed(
        std::move(head), std::make_unique<store_source>(storage, std::move(chunks), start, end));
}

net::awaitable<response> streamed_content(db::pool& pool, store::store& storage,
                                          const node_info& node, std::string_view mime) {
    co_return co_await streamed_node_content(pool, storage, node, mime, nullptr, {});
}

net::awaitable<response> streamed_content_ranged(db::pool& pool, store::store& storage,
                                                 const node_info& node, std::string_view mime,
                                                 const request& req,
                                                 std::string_view download_name) {
    co_return co_await streamed_node_content(pool, storage, node, mime, &req, download_name);
}

namespace {

std::optional<std::vector<unsigned char>> base64_decode(std::string_view in) {
    const auto value_of = [](char c) -> int {
        if (c >= 'A' && c <= 'Z')
            return c - 'A';
        if (c >= 'a' && c <= 'z')
            return c - 'a' + 26;
        if (c >= '0' && c <= '9')
            return c - '0' + 52;
        if (c == '+')
            return 62;
        if (c == '/')
            return 63;
        return -1;
    };
    while (!in.empty() && in.back() == '=') {
        in.remove_suffix(1);
    }
    std::vector<unsigned char> out;
    int buffer = 0;
    int bits = 0;
    for (const char c : in) {
        const int v = value_of(c);
        if (v < 0) {
            return std::nullopt;
        }
        buffer = (buffer << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<unsigned char>((buffer >> bits) & 0xff));
        }
    }
    return out;
}

} // namespace

// A bare ECDH P-256 SPKI is fixed except for the point: 26 DER header
// bytes, then 0x04 + 64 coordinate bytes. Junk would fail at peers anyway.
bool is_p256_spki(const std::string& text) {
    static constexpr std::array<unsigned char, 26> kPrefix = {
        0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02, 0x01,
        0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07, 0x03, 0x42, 0x00};
    const auto der = base64_decode(text);
    return der.has_value() && der->size() == 91 &&
           std::equal(kPrefix.begin(), kPrefix.end(), der->begin()) && (*der)[26] == 0x04;
}

} // namespace ether::sync
