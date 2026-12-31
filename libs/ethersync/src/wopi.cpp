// WOPI host: the protocol Ether serves to an external office editor
// (OnlyOffice/Collabora). The editor calls /wopi/files/... with a
// short-lived access token minted per (user, node); Ether's grants remain
// the source of truth — the write bit is recomputed on every call, so a
// revoked member's session dies with the token.

#include "ether/sync/routes.hpp"

#include <algorithm>
#include <boost/asio/ssl.hpp>
#include <boost/beast.hpp>
#include <boost/json.hpp>
#include <boost/url.hpp>
#include <cctype>
#include <chrono>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include <spdlog/spdlog.h>

#include <ether/auth/http.hpp>
#include <ether/auth/sessions.hpp>
#include <ether/content/hash.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>
#include <ether/sync/jwt.hpp>
#include <ether/sync/repo.hpp>

#include "repo_shared.hpp"

namespace ether::sync {

namespace http = ether::http;
namespace auth = ether::auth;
namespace db = ether::db;
namespace store = ether::store;
namespace json = boost::json;
namespace beast = boost::beast;
namespace net = boost::asio;
namespace ssl = net::ssl;
using request = http::request;
using response = http::response;
using params = std::map<std::string, std::string>;

namespace {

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

// Editors authenticate with the access_token query parameter only.
net::awaitable<wopi_grant> require_wopi_grant(db::pool& pool, const request& req) {
    const auto token = query_param(req, "access_token");
    if (!token.has_value()) {
        throw http::http_error{http::status::unauthorized, "Missing access token"};
    }
    auto grant = co_await resolve_wopi_token(pool, *token);
    if (!grant.has_value()) {
        throw http::http_error{http::status::unauthorized, "Invalid access token"};
    }
    co_return *grant;
}

response empty_ok() {
    response res{http::status::ok, 11};
    res.prepare_payload();
    return res;
}

response lock_conflict(const std::optional<wopi_lock>& current) {
    response res{http::status::conflict, 11};
    if (current.has_value()) {
        res.set("X-WOPI-Lock", current->lock_value);
    }
    res.prepare_payload();
    return res;
}

// PutFile: the editor POSTs the saved document as a new node version. Both
// the spec's /contents endpoint and the bare file path accept it.
net::awaitable<response> put_file(db::pool& pool, store::store& storage, const wopi_grant& grant,
                                  const request& req, const std::string& nid,
                                  const std::optional<wopi_lock>& current, bool lock_owner) {
    if (!grant.can_write) {
        throw http::http_error{http::status::forbidden, "Read-only access token"};
    }
    if (current.has_value() && !lock_owner) {
        co_return lock_conflict(current);
    }
    const auto bytes = store::as_bytes(std::string_view{req.body().data(), req.body().size()});
    const auto hash = co_await storage.ingest_plain(bytes);
    // The editor's PUT rode through us; commit's possession gate still needs
    // the bytes staged as the grant user's upload.
    co_await record_chunk_uploads(pool, grant.user.id, {hash});
    commit_request commit_req;
    commit_req.node_id = nid;
    commit_req.chunks.push_back(
        manifest_chunk{.hash_hex = hash, .size = bytes.size(), .offset = 0});
    commit_req.size = bytes.size();
    const auto result = co_await commit(pool, grant.user, "", commit_req);
    response res{http::status::ok, 11};
    res.set("X-WOPI-ItemVersion", result.version_id);
    res.prepare_payload();
    co_return res;
}

// Office documents keep their type here rather than the media table in
// routes.cpp: unknown media downloads, office files go to the editor.
std::string_view office_mime(std::string_view name) {
    static constexpr std::pair<std::string_view, std::string_view> kTypes[] = {
        {".odt", "application/vnd.oasis.opendocument.text"},
        {".ods", "application/vnd.oasis.opendocument.spreadsheet"},
        {".odp", "application/vnd.oasis.opendocument.presentation"},
        {".doc", "application/msword"},
        {".docx", "application/vnd.openxmlformats-officedocument.wordprocessingml.document"},
        {".xls", "application/vnd.ms-excel"},
        {".xlsx", "application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"},
        {".ppt", "application/vnd.ms-powerpoint"},
        {".pptx", "application/vnd.openxmlformats-officedocument.presentationml.presentation"},
        {".csv", "text/csv"},
        {".rtf", "application/rtf"},
        {".txt", "text/plain"},
        // Editor handles these too (DS 10: pdf editing, the rest view-only).
        {".pdf", "application/pdf"},
        {".djvu", "image/vnd.djvu"},
        {".oxps", "application/oxps"},
        {".xps", "application/vnd.ms-xpsdocument"},
    };
    for (const auto& [ext, type] : kTypes) {
        if (name.size() >= ext.size() && name.substr(name.size() - ext.size()) == ext) {
            return type;
        }
    }
    return "application/octet-stream";
}

std::string file_extension(std::string_view name) {
    const auto dot = name.find_last_of('.');
    if (dot == std::string_view::npos || dot + 1 == name.size()) {
        return {};
    }
    std::string ext{name.substr(dot + 1)};
    std::ranges::transform(ext, ext.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext;
}

// DocsAPI documentType from the file extension (word/cell/slide; unknown
// text-like formats open as documents).
std::string_view document_type(std::string_view ext) {
    if (ext == "ods" || ext == "xls" || ext == "xlsx" || ext == "csv") {
        return "cell";
    }
    if (ext == "odp" || ext == "ppt" || ext == "pptx") {
        return "slide";
    }
    return "word";
}

// ---- editor discovery -----------------------------------------------------------

// urlsrc templates from the editor's /hosting/discovery, cached for an hour.
// The XML is flat <app><action name= ext= urlsrc=> rows; a tiny scanner
// avoids an XML dependency.
struct discovery_cache {
    mutable std::mutex mu;
    std::chrono::steady_clock::time_point fetched{};
    std::map<std::string, std::string> edit; // ext -> urlsrc template
    std::map<std::string, std::string> view;
};

discovery_cache& discovery() {
    static discovery_cache cache;
    return cache;
}

std::string_view xml_attr(std::string_view tag, std::string_view key) {
    const std::string needle = std::string{key} + "=";
    auto pos = tag.find(needle);
    if (pos == std::string_view::npos) {
        return {};
    }
    pos += needle.size();
    const char quote = pos < tag.size() ? tag[pos] : '"';
    if (quote != '"' && quote != '\'') {
        return {};
    }
    ++pos;
    const auto end = tag.find(quote, pos);
    return end == std::string_view::npos ? std::string_view{} : tag.substr(pos, end - pos);
}

std::string xml_unescape(std::string_view text) {
    static constexpr std::pair<std::string_view, char> kEntities[] = {
        {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}};
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '&') {
            out += text[i];
            continue;
        }
        bool replaced = false;
        for (const auto& [entity, ch] : kEntities) {
            if (text.compare(i, entity.size(), entity) == 0) {
                out += ch;
                i += entity.size() - 1;
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            out += text[i];
        }
    }
    return out;
}

// Discovery templates carry <param=VALUE&> placeholder groups (WOPI spec):
// hosts strip them. The editor page is a form-POST target (wopisrc rides in
// the action query, the access token in the body), so the template is
// normalized to a clean URL — Collabora's trailing empty WOPISrc= query
// included in the strip.
std::string normalize_urlsrc(std::string_view urlsrc) {
    std::string out;
    out.reserve(urlsrc.size());
    std::size_t i = 0;
    while (i < urlsrc.size()) {
        if (urlsrc[i] == '<') {
            const auto close = urlsrc.find('>', i);
            if (close == std::string_view::npos) {
                break;
            }
            i = close + 1; // drop the placeholder group
            continue;
        }
        out += urlsrc[i++];
    }
    while (out.ends_with('&') || out.ends_with('?')) {
        out.pop_back();
    }
    if (out.ends_with("WOPISrc=")) {
        out.resize(out.size() - std::string_view{"WOPISrc="}.size());
        while (out.ends_with('&') || out.ends_with('?')) {
            out.pop_back();
        }
    }
    return out;
}

void parse_discovery(std::string_view xml) {
    discovery_cache& cache = discovery();
    const std::lock_guard lock{cache.mu};
    cache.edit.clear();
    cache.view.clear();
    for (auto pos = xml.find("<action "); pos != std::string_view::npos;
         pos = xml.find("<action ", pos + 1)) {
        const auto end = xml.find('>', pos);
        if (end == std::string_view::npos) {
            break;
        }
        const std::string_view tag = xml.substr(pos, end - pos);
        const auto name = xml_attr(tag, "name");
        const auto ext = xml_attr(tag, "ext");
        const auto urlsrc = xml_attr(tag, "urlsrc");
        if (ext.empty() || urlsrc.empty()) {
            continue;
        }
        if (name == "edit") {
            cache.edit[std::string{ext}] = normalize_urlsrc(xml_unescape(urlsrc));
        } else if (name == "view") {
            cache.view[std::string{ext}] = normalize_urlsrc(xml_unescape(urlsrc));
        }
    }
    cache.fetched = std::chrono::steady_clock::now();
}

ssl::context& client_tls() {
    // Magic static: initialized exactly once, thread-safely (a hand-rolled
    // "static bool ready" let concurrent first callers race on the context).
    static ssl::context ctx = [] {
        ssl::context c{ssl::context::tls_client};
        c.set_default_verify_paths();
        c.set_verify_mode(ssl::verify_peer);
        return c;
    }();
    return ctx;
}

// Plain beast GET (Connection: close) to an absolute http(s) URL. The
// socket closes in the stream destructor.
net::awaitable<std::string> http_get(const std::string& url) {
    const auto parsed = boost::urls::parse_uri(url);
    if (!parsed.has_value()) {
        throw http::http_error{http::status::bad_gateway, "Bad editor URL", url};
    }
    const auto host = parsed->host();
    const auto port = parsed->port().empty()
                          ? (parsed->scheme_id() == boost::urls::scheme::https ? "443" : "80")
                          : std::string{parsed->port()};
    const std::string path = std::string{parsed->path().empty() ? "/" : parsed->path()} +
                             (parsed->has_query() ? "?" + std::string{parsed->query()} : "");
    const bool use_tls = parsed->scheme_id() == boost::urls::scheme::https;

    beast::http::request<beast::http::empty_body> req{beast::http::verb::get, path, 11};
    // The editor builds discovery URLs from Host; keep any explicit port.
    req.set(beast::http::field::host,
            port == "80" || port == "443" ? std::string{host} : std::string{host} + ":" + port);
    req.set(beast::http::field::user_agent, "etherd");
    // A 404 from a misconfigured editor must surface as an error, not cache
    // as an empty template set for an hour.
    req.set(beast::http::field::connection, "close");

    auto executor = co_await net::this_coro::executor;
    net::ip::tcp::resolver resolver{executor};
    const auto endpoints = co_await resolver.async_resolve(host, port, net::use_awaitable);
    beast::flat_buffer buffer;
    beast::http::response<beast::http::string_body> res;

    if (use_tls) {
        ssl::stream<beast::tcp_stream> stream{beast::tcp_stream{executor}, client_tls()};
        auto& wire = stream.next_layer();
        wire.expires_after(std::chrono::seconds{10});
        co_await wire.async_connect(endpoints, net::use_awaitable);
        // The OpenSSL macro's C-style cast fires gcc -Wold-style-cast at the use site.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wold-style-cast"
        if (!SSL_set_tlsext_host_name(stream.native_handle(), host.c_str())) {
            throw http::http_error{http::status::bad_gateway, "SNI failed", url};
        }
        // verify_peer alone accepts any CA-trusted cert: pin the host.
        X509_VERIFY_PARAM* param = SSL_get0_param(stream.native_handle());
        X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        if (X509_VERIFY_PARAM_set1_host(param, host.c_str(), 0) != 1) {
            throw http::http_error{http::status::bad_gateway, "Host verification failed", url};
        }
#pragma GCC diagnostic pop
        co_await stream.async_handshake(ssl::stream_base::client, net::use_awaitable);
        co_await beast::http::async_write(stream, req, net::use_awaitable);
        co_await beast::http::async_read(stream, buffer, res, net::use_awaitable);
    } else {
        beast::tcp_stream stream{executor};
        stream.expires_after(std::chrono::seconds{10});
        co_await stream.async_connect(endpoints, net::use_awaitable);
        co_await beast::http::async_write(stream, req, net::use_awaitable);
        co_await beast::http::async_read(stream, buffer, res, net::use_awaitable);
    }
    if (res.result() != beast::http::status::ok) {
        throw http::http_error{http::status::bad_gateway, "Editor discovery failed",
                               url + " answered " + std::to_string(res.result_int())};
    }
    co_return res.body();
}

// Refreshes the discovery cache when stale. http_get bounds itself with the
// stream timer; network failures are rethrown as 503s (a broken editor URL
// must surface, not mask as an empty template set for an hour).
net::awaitable<void> refresh_discovery(const std::string& office_url) {
    {
        const discovery_cache& cache = discovery();
        const std::lock_guard lock{cache.mu};
        if (std::chrono::steady_clock::now() - cache.fetched < std::chrono::hours{1} &&
            !cache.edit.empty()) {
            co_return;
        }
    }
    // One refresh at a time: without this gate every concurrent request
    // fetched discovery simultaneously once the cache went stale.
    static std::mutex refresh_mu;
    {
        const std::lock_guard refresh_lock{refresh_mu};
        const discovery_cache& cache = discovery();
        const std::lock_guard lock{cache.mu};
        if (std::chrono::steady_clock::now() - cache.fetched < std::chrono::hours{1} &&
            !cache.edit.empty()) {
            co_return; // someone else refreshed while we waited
        }
    }
    const std::string url = office_url + "/hosting/discovery";
    try {
        parse_discovery(co_await http_get(url));
    } catch (const http::http_error&) {
        throw;
    } catch (const std::exception& err) {
        throw http::http_error{http::status::service_unavailable, "Editor unreachable",
                               "could not fetch " + url + ": " + err.what()};
    }
    co_return;
}

} // namespace

// http://host:port/path?q -> /office/path?q (empty on a parse failure).
std::string to_same_origin(std::string_view absolute) {
    const auto parsed = boost::urls::parse_uri(absolute);
    if (!parsed.has_value()) {
        return std::string{absolute};
    }
    // encoded_* keeps the urlsrc verbatim (path()/query() would decode).
    std::string out = "/office";
    out.append(parsed->encoded_path());
    if (!parsed->encoded_query().empty()) {
        out += "?";
        out.append(parsed->encoded_query());
    }
    return out;
}

void wire_wopi_routes(http::router& routes, db::pool& pool, store::store& storage,
                      std::string office_url, std::string office_wopi_url,
                      std::string office_jwt_secret, bool same_origin_proxy) {
    // CheckFileInfo: capabilities and identity for the editor session. The
    // write bit is recomputed from the live grant, not remembered from mint.
    routes.add(http::verb::get, "/wopi/files/{nid}",
               [&pool](const request& req, const params& p) -> http::net::awaitable<response> {
                   const auto grant = co_await require_wopi_grant(pool, req);
                   if (grant.node_id != p.at("nid")) {
                       throw http::http_error{http::status::forbidden,
                                              "Token does not cover this file"};
                   }
                   const node_info node = co_await get_node(pool, grant.user, p.at("nid"));
                   const bool can_write =
                       grant.can_write &&
                       (co_await role_on_node(pool, grant.user, node)) >= access_role::editor;
                   std::string last_modified = node.created_at;
                   {
                       auto newest = co_await pool.query(
                           "SELECT created_at::text FROM versions WHERE node_id = $1::uuid "
                           "ORDER BY created_at DESC LIMIT 1",
                           {node.id});
                       if (!newest.rows.empty()) {
                           last_modified = *newest.rows[0].cells[0];
                       }
                   }
                   co_return http::make_json(
                       http::status::ok,
                       json::object{{"BaseFileName", node.name},
                                    {"Size", node.size},
                                    {"Version", node.current_version_id.value_or("0")},
                                    {"LastModifiedTime", last_modified},
                                    // WOPI spec: dot-prefixed; OnlyOffice strips the dot itself.
                                    {"FileExtension", "." + file_extension(node.name)},
                                    {"UserId", grant.user.id},
                                    {"UserFriendlyName", grant.user.username},
                                    {"UserCanWrite", can_write},
                                    {"ReadOnly", !can_write},
                                    {"SupportsUpdate", true},
                                    {"SupportsLocks", true},
                                    // No PutRelativeFile yet: advertising Save As
                                    // makes editors offer it and then fail.
                                    {"UserCanNotWriteRelative", true}});
               });

    routes.add(
        http::verb::get, "/wopi/files/{nid}/contents",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto grant = co_await require_wopi_grant(pool, req);
            if (grant.node_id != p.at("nid")) {
                throw http::http_error{http::status::forbidden, "Token does not cover this file"};
            }
            const node_info node = co_await get_node(pool, grant.user, p.at("nid"));
            co_return co_await streamed_content(pool, storage, node, office_mime(node.name));
        });

    // The WOPI spec's PutFile endpoint: editors POST the saved bytes here
    // (X-WOPI-Override: PUT). OnlyOffice and Collabora both use this path.
    routes.add(
        http::verb::post, "/wopi/files/{nid}/contents",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto grant = co_await require_wopi_grant(pool, req);
            if (grant.node_id != p.at("nid")) {
                throw http::http_error{http::status::forbidden, "Token does not cover this file"};
            }
            const auto current = co_await get_wopi_lock(pool, p.at("nid"));
            const bool lock_owner = current.has_value() && current->user_id == grant.user.id;
            co_return co_await put_file(pool, storage, grant, req, p.at("nid"), current,
                                        lock_owner);
        });

    // The WOPI write side: PUT saves a new version; LOCK/UNLOCK/REFRESH_LOCK/
    // GET_LOCK carry the editor's cooperative lock (X-WOPI-Override header).
    routes.add(
        http::verb::post, "/wopi/files/{nid}",
        [&pool, &storage](const request& req, const params& p) -> http::net::awaitable<response> {
            const auto grant = co_await require_wopi_grant(pool, req);
            if (grant.node_id != p.at("nid")) {
                throw http::http_error{http::status::forbidden, "Token does not cover this file"};
            }
            const std::string override_header{req["X-WOPI-Override"]};
            const std::string lock_header{req["X-WOPI-Lock"]};
            const auto current = co_await get_wopi_lock(pool, p.at("nid"));
            const bool lock_owner = current.has_value() && current->user_id == grant.user.id;

            if (override_header == "PUT") {
                co_return co_await put_file(pool, storage, grant, req, p.at("nid"), current,
                                            lock_owner);
            }
            if (override_header == "GET_LOCK") {
                response res{http::status::ok, 11};
                res.set("X-WOPI-Lock", current.has_value() ? current->lock_value : "");
                res.prepare_payload();
                co_return res;
            }
            if (override_header == "LOCK" || override_header == "REFRESH_LOCK" ||
                override_header == "UNLOCK") {
                if (!grant.can_write) {
                    throw http::http_error{http::status::forbidden, "Read-only access token"};
                }
                // The 24h token can outlive its membership: recheck the live role.
                const node_info node = co_await get_node(pool, grant.user, p.at("nid"));
                if ((co_await role_on_node(pool, grant.user, node)) < access_role::editor) {
                    throw http::http_error{http::status::forbidden, "Write access revoked"};
                }
            }
            if (override_header == "LOCK" || override_header == "REFRESH_LOCK") {
                if (lock_header.empty()) {
                    throw http::http_error{http::status::bad_request, "Missing X-WOPI-Lock"};
                }
                // Read-modify-write under a per-node advisory lock.
                bool conflict = false;
                std::optional<wopi_lock> holder;
                co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
                    co_await tx.query("SELECT pg_advisory_xact_lock(hashtext($1))",
                                      {std::string{p.at("nid")}});
                    const auto locked =
                        co_await tx.query("SELECT lock_value, user_id::text FROM wopi_locks "
                                          "WHERE node_id = $1::uuid AND expires_at > now()",
                                          {std::string{p.at("nid")}});
                    if (!locked.rows.empty()) {
                        const wopi_lock held{.lock_value = *locked.rows[0].cells[0],
                                             .user_id = *locked.rows[0].cells[1]};
                        if (held.user_id != grant.user.id && held.lock_value != lock_header) {
                            conflict = true;
                            // Echo the CURRENT holder: the pre-transaction
                            // snapshot may name a lock that already expired.
                            holder = held;
                            co_return;
                        }
                    }
                    co_await tx.query(
                        "INSERT INTO wopi_locks (node_id, lock_value, user_id, expires_at) "
                        "VALUES ($1::uuid, $2, $3::uuid, now() + interval '30 minutes') "
                        "ON CONFLICT (node_id) DO UPDATE SET lock_value = $2, user_id = $3::uuid, "
                        "expires_at = now() + interval '30 minutes'",
                        {std::string{p.at("nid")}, lock_header, grant.user.id});
                });
                if (conflict) {
                    co_return lock_conflict(holder);
                }
                co_return empty_ok();
            }
            if (override_header == "UNLOCK") {
                // The lock string must match, holder or not — and the check
                // and the delete are one serialized step.
                bool conflict = false;
                co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
                    co_await tx.query("SELECT pg_advisory_xact_lock(hashtext($1))",
                                      {std::string{p.at("nid")}});
                    const auto deleted = co_await tx.query(
                        "DELETE FROM wopi_locks WHERE node_id = $1::uuid AND lock_value = $2 "
                        "RETURNING 1",
                        {std::string{p.at("nid")}, lock_header});
                    conflict = deleted.rows.empty();
                });
                if (conflict) {
                    co_return lock_conflict(current);
                }
                co_return empty_ok();
            }
            throw http::http_error{http::status::not_implemented, "Unsupported X-WOPI-Override",
                                   override_header};
        });

    // SPA helpers (bearer auth). Minting re-checks membership so a revoked
    // user cannot obtain a fresh editor session.
    routes.add(
        http::verb::post, "/api/v1/office/tokens",
        [&pool](const request& req, const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            co_return http::make_json(
                http::status::ok,
                json::object{{"token", co_await mint_wopi_token(
                                           pool, actor, http::require_string(body, "node_id"))}});
        });

    routes.add(http::verb::get, "/api/v1/office/editor-info",
               [&pool, office_url, office_wopi_url, same_origin = same_origin_proxy](
                   const request& req, const params&) -> http::net::awaitable<response> {
                   (void)co_await auth::require_user(pool, req);
                   if (office_url.empty()) {
                       throw http::http_error{http::status::service_unavailable,
                                              "Office editing is not configured",
                                              "set [office] url and wopi_url in ether.toml"};
                   }
                   const auto ext = query_param(req, "ext");
                   if (!ext.has_value() || ext->empty()) {
                       throw http::http_error{http::status::bad_request, "Missing ext parameter"};
                   }
                   co_await refresh_discovery(office_url);
                   std::string urlsrc;
                   {
                       const discovery_cache& cache = discovery();
                       const std::lock_guard lock{cache.mu};
                       if (const auto it = cache.edit.find(*ext); it != cache.edit.end()) {
                           urlsrc = it->second;
                       } else if (const auto view = cache.view.find(*ext);
                                  view != cache.view.end()) {
                           urlsrc = view->second;
                       }
                   }
                   if (urlsrc.empty()) {
                       throw http::http_error{http::status::not_found, "Unsupported extension",
                                              "the editor cannot open ." + *ext + " files"};
                   }
                   co_return http::make_json(
                       http::status::ok,
                       json::object{{"url", same_origin ? to_same_origin(urlsrc) : urlsrc},
                                    {"wopi_url", office_wopi_url}});
               });

    // Full DocsAPI config for one document, built server-side so it can be
    // signed when [office] jwt_secret is set (browser JWT: the token's
    // payload claim embeds the config). The WOPI access token stays out of
    // it — the SPA keeps posting it as the editor page's access_token field,
    // wopisrc rides the action URL, and the config rides docs_api_config.
    routes.add(
        http::verb::get, "/api/v1/office/editor-config",
        [&pool, office_url, office_wopi_url, jwt_secret = std::move(office_jwt_secret),
         same_origin = same_origin_proxy](const request& req,
                                          const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            if (office_url.empty()) {
                throw http::http_error{http::status::service_unavailable,
                                       "Office editing is not configured",
                                       "set [office] url and wopi_url in ether.toml"};
            }
            const auto nid = query_param(req, "node");
            if (!nid.has_value() || nid->empty()) {
                throw http::http_error{http::status::bad_request, "Missing node parameter"};
            }
            // Same grant checks as token minting: visibility first, write
            // bit from the live role (revoked members get no fresh config).
            const node_info node = co_await get_node(pool, actor, *nid);
            const bool can_write =
                (co_await role_on_node(pool, actor, node)) >= access_role::editor;
            const std::string ext = file_extension(node.name);
            co_await refresh_discovery(office_url);
            std::string urlsrc;
            {
                const discovery_cache& cache = discovery();
                const std::lock_guard lock{cache.mu};
                if (const auto it = cache.edit.find(ext); it != cache.edit.end()) {
                    urlsrc = it->second;
                } else if (const auto view = cache.view.find(ext); view != cache.view.end()) {
                    urlsrc = view->second;
                }
            }
            if (urlsrc.empty()) {
                throw http::http_error{http::status::not_found, "Unsupported extension",
                                       "the editor cannot open ." + ext + " files"};
            }
            json::object config{
                {"documentType", document_type(ext)},
                {"document", json::object{{"fileType", ext},
                                          {"key", node.current_version_id.value_or("0")},
                                          {"title", node.name}}},
                {"editorConfig",
                 json::object{{"mode", can_write ? "edit" : "view"},
                              {"lang", "en"},
                              {"user", json::object{{"id", actor.id}, {"name", actor.username}}},
                              {"customization", json::object{{"forcesave", true}}}}}};
            json::object out{{"urlsrc", same_origin ? to_same_origin(urlsrc) : urlsrc},
                             {"wopi_url", office_wopi_url}};
            if (!jwt_secret.empty()) {
                const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count();
                const json::object payload{{"payload", config}, {"exp", now + 3600}};
                out["token"] = make_hs256_jwt(jwt_secret, json::serialize(payload));
            }
            out["config"] = std::move(config);
            co_return http::make_json(http::status::ok, out);
        });
}

} // namespace ether::sync
