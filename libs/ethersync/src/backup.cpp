#include "ether/sync/backup.hpp"
#include "routes_detail.hpp" // index_audio_meta: the restore re-indexes audio

#include <boost/json.hpp>

#include <algorithm>
#include <chrono>
#include <ctime>
#include <format>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>
#include <ether/sync/repo.hpp>
#include <ether/sync/zip.hpp>

#include "repo_shared.hpp" // may_reference_chunks: the restore's possession gate

namespace ether::sync::backup {
namespace {

namespace json = boost::json;
namespace http = ether::http;

struct plan_item {
    std::string name{}; // zip entry name
    std::string text{}; // materialized content (non-file items)
    bool is_file{false};
    std::vector<std::string> hashes{}; // file content, assembly order
    std::int64_t size{0};
    std::string current_version_id{}; // for content_hashes()
};

struct space_plan {
    std::string name;
    std::string kind;
    std::string zip_prefix;
    json::array grants; // informational: [{"username","role"}]
    std::vector<plan_item> items;
};

struct backup_plan {
    std::vector<space_plan> spaces;
    std::vector<plan_item> account; // data/ and sealed/ entries
    std::string manifest_text;
};

std::string date_compact() {
    const std::time_t now = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    std::tm tm{};
    gmtime_r(&now, &tm);
    return std::format("{:04}{:02}{:02}", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

// Comma-joined ids (the book_ids string_agg here) split back into a list.
std::vector<std::string> split_commas(const std::string& joined) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= joined.size()) {
        const std::size_t comma = joined.find(',', start);
        const std::string part =
            joined.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        if (!part.empty()) {
            out.push_back(part);
        }
        if (comma == std::string::npos) {
            break;
        }
        start = comma + 1;
    }
    return out;
}

// Node tree of one space -> zip items. Folder paths are joined from names;
// parent rows may come in any order (memoized recursion).
net::awaitable<std::vector<plan_item>> file_items(db::pool& pool, const std::string& sid,
                                                  const std::string& prefix) {
    auto rows = co_await pool.query(
        "SELECT id::text, parent_id::text, name, is_dir::int, "
        "COALESCE((SELECT size FROM versions WHERE id = n.current_version_id), 0)::text, "
        "current_version_id::text FROM nodes n WHERE space_id = $1::uuid "
        "AND deleted_at IS NULL ORDER BY created_at",
        {sid});
    // id -> (parent, name, is_dir, size, version)
    struct raw_node {
        std::string parent;
        std::string name;
        bool is_dir;
        std::int64_t size{0};
        std::string version;
    };
    std::map<std::string, raw_node> nodes;
    for (const auto& row : rows.rows) {
        const auto& c = row.cells;
        nodes.emplace(*c[0], raw_node{.parent = c[1].value_or(""),
                                      .name = *c[2],
                                      .is_dir = *c[3] == "1",
                                      .size = std::stoll(c[4].value_or("0")),
                                      .version = c[5].value_or("")});
    }
    std::map<std::string, std::string> paths; // id -> path under the space root
    const auto path_of = [&](auto&& self, const std::string& id) -> std::string {
        const auto found = paths.find(id);
        if (found != paths.end()) {
            return found->second;
        }
        std::string out;
        const auto it = nodes.find(id);
        if (it != nodes.end() && !it->second.parent.empty()) {
            out = self(self, it->second.parent) + "/" + it->second.name;
        } else if (it != nodes.end()) {
            out = it->second.name;
        }
        paths.emplace(id, out);
        return out;
    };

    std::vector<plan_item> items;
    for (const auto& [id, node] : nodes) {
        const std::string rel = path_of(path_of, id);
        if (rel.empty()) {
            continue;
        }
        plan_item item;
        item.name = prefix + "/" + rel;
        if (node.is_dir || node.version.empty()) {
            continue; // folders are implied by file paths
        }
        item.is_file = true;
        item.size = node.size;
        item.current_version_id = node.version;
        node_info info{};
        info.id = id;
        info.name = node.name;
        info.current_version_id = node.version;
        info.size = node.size;
        try {
            item.hashes = co_await content_hashes(pool, info);
        } catch (const http::http_error&) {
            continue; // contentless placeholder: skip, keep the archive going
        }
        items.push_back(std::move(item));
    }
    co_return items;
}

net::awaitable<std::string> board_markdown(db::pool& pool, const std::string& sid,
                                           const std::string& space_name) {
    auto rows = co_await pool.query("SELECT title, author, created_at::text, body FROM board_posts "
                                    "WHERE space_id = $1::uuid ORDER BY created_at",
                                    {sid});
    std::string out = std::format("# Board: {}\n\n", space_name);
    for (const auto& row : rows.rows) {
        const auto& c = row.cells;
        out += std::format("## {} — {} · {}\n\n{}\n\n", c[0].value_or("(untitled)"),
                           c[1].value_or(""), c[2].value_or(""), c[3].value_or(""));
    }
    co_return out;
}

net::awaitable<std::string> calendar_ics(db::pool& pool, const std::string& sid) {
    auto rows = co_await pool.query(
        "SELECT title, starts_at::text, ends_at::text, all_day::int, description "
        "FROM calendar_events WHERE space_id = $1::uuid ORDER BY starts_at",
        {sid});
    std::string out = "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//ether//backup//EN\r\n";
    for (const auto& row : rows.rows) {
        const auto& c = row.cells;
        out += "BEGIN:VEVENT\r\nSUMMARY:";
        out += c[0].value_or("");
        out += "\r\nDTSTART:";
        out += c[1].value_or("");
        if (c[2].has_value()) {
            out += "\r\nDTEND:";
            out += *c[2];
        }
        if (c[4].has_value() && !c[4]->empty()) {
            out += "\r\nDESCRIPTION:";
            out += *c[4];
        }
        out += "\r\nEND:VEVENT\r\n";
    }
    out += "END:VCALENDAR\r\n";
    co_return out;
}

net::awaitable<std::string> recipes_json(db::pool& pool, const std::string& sid) {
    // Book membership rides recipe_book_members (migration 021 dropped the
    // single book_id): export book ids, the REST API's book_ids shape.
    auto rows = co_await pool.query(
        "SELECT r.title, r.description, r.ingredients, r.steps, r.tags, r.servings, "
        "r.prep_minutes, r.cook_minutes, "
        "COALESCE((SELECT string_agg(m.book_id::text, ',') FROM recipe_book_members m "
        "WHERE m.recipe_id = r.id), '') FROM recipes r WHERE r.space_id = $1::uuid "
        "ORDER BY r.created_at",
        {sid});
    json::array out;
    for (const auto& row : rows.rows) {
        const auto& c = row.cells;
        json::array book_ids;
        for (const auto& book : split_commas(*c[8])) {
            book_ids.push_back(json::string{book});
        }
        json::object recipe{{"title", c[0].value_or("")},
                            {"description", c[1].value_or("")},
                            {"book_ids", std::move(book_ids)},
                            {"servings", c[5].value_or("")}};
        recipe["ingredients"] = json::parse(c[2].value_or("[]"));
        recipe["steps"] = json::parse(c[3].value_or("[]"));
        recipe["tags"] = json::parse(c[4].value_or("[]"));
        recipe["prep_minutes"] = c[6].has_value() ? json::value{*c[6]} : json::value{};
        recipe["cook_minutes"] = c[7].has_value() ? json::value{*c[7]} : json::value{};
        out.push_back(std::move(recipe));
    }
    co_return json::serialize(json::object{{"recipes", out}});
}

net::awaitable<std::string> contacts_json(db::pool& pool, const std::string& sid) {
    auto rows = co_await pool.query(
        "SELECT c.name, c.organization, to_jsonb(c.emails)::text, to_jsonb(c.phones)::text, "
        "c.address, c.birthday, c.notes, "
        "CASE WHEN u.id IS NULL THEN '' WHEN u.domain = '' THEN u.username "
        "ELSE u.username || '@' || u.domain END FROM contacts c "
        "LEFT JOIN users u ON u.id = c.linked_user_id WHERE c.space_id = $1::uuid "
        "ORDER BY lower(c.name)",
        {sid});
    json::array out;
    for (const auto& row : rows.rows) {
        const auto& c = row.cells;
        json::object contact{{"name", c[0].value_or("")},
                             {"organization", c[1].value_or("")},
                             {"address", c[4].value_or("")},
                             {"birthday", c[5].value_or("")},
                             {"notes", c[6].value_or("")}};
        contact["emails"] = json::parse(c[2].value_or("{}"));
        contact["phones"] = json::parse(c[3].value_or("{}"));
        contact["linked"] = c[7].value_or("");
        out.push_back(std::move(contact));
    }
    co_return json::serialize(json::object{{"contacts", out}});
}

// Vault + chat leave only as sealed blobs: the server cannot decrypt them,
// and the PBKDF2 salt rides along so the same master password re-derives the
// key after a restore (even to another account or server).
net::awaitable<std::string> sealed_vault_json(db::pool& pool, const auth::user& actor) {
    auto vault =
        co_await pool.query("SELECT name, kdf, salt, iterations::text, check_blob, recovery_salt, "
                            "recovery_blob FROM vaults WHERE user_id = $1::uuid",
                            {actor.id});
    if (vault.rows.empty()) {
        co_return std::string{};
    }
    const auto& v = vault.rows[0].cells;
    auto items =
        co_await pool.query("SELECT v.blob, v.iv, v.updated_at::text FROM vault_items v "
                            "JOIN vaults s ON s.id = v.vault_id WHERE s.user_id = $1::uuid "
                            "ORDER BY v.updated_at",
                            {actor.id});
    json::array entries;
    for (const auto& row : items.rows) {
        entries.push_back(json::object{{"blob", row.cells[0].value_or("")},
                                       {"iv", row.cells[1].value_or("")},
                                       {"updated_at", row.cells[2].value_or("")}});
    }
    co_return json::serialize(json::object{{"name", v[0].value_or("")},
                                           {"kdf", v[1].value_or("")},
                                           {"salt", v[2].value_or("")},
                                           {"iterations", v[3].value_or("")},
                                           {"check_blob", v[4].value_or("")},
                                           {"recovery_salt", v[5].value_or("")},
                                           {"recovery_blob", v[6].value_or("")},
                                           {"items", entries}});
}

net::awaitable<std::string> sealed_chat_json(db::pool& pool, const auth::user& actor) {
    auto identity = co_await pool.query(
        "SELECT public_key, blob, iv FROM chat_identities WHERE user_id = $1::uuid", {actor.id});
    json::object out{
        {"identity", identity.rows.empty()
                         ? json::value{nullptr}
                         : json::object{{"public_key", identity.rows[0].cells[0].value_or("")},
                                        {"sealed_private", identity.rows[0].cells[1].value_or("")},
                                        {"iv", identity.rows[0].cells[2].value_or("")}}}};
    auto convos = co_await pool.query(
        "SELECT c.id::text, c.kind, c.title, c.created_at::text FROM conversations c "
        "JOIN conversation_members m ON m.conversation_id = c.id AND m.user_id = $1::uuid "
        "ORDER BY c.created_at",
        {actor.id});
    json::array conversations;
    for (const auto& row : convos.rows) {
        const std::string cid = *row.cells[0];
        auto messages =
            co_await pool.query("SELECT u.username, m.body, m.iv, m.created_at::text FROM messages "
                                "m JOIN users u ON u.id = m.sender_id "
                                "WHERE m.conversation_id = $1::uuid ORDER BY m.created_at",
                                {cid});
        auto keys = co_await pool.query(
            "SELECT wrapped_by::text, blob, iv, generation FROM conversation_keys "
            "WHERE conversation_id = $1::uuid AND user_id = $2::uuid "
            "ORDER BY generation",
            {cid, actor.id});
        json::array msgs;
        for (const auto& m : messages.rows) {
            msgs.push_back(json::object{{"sender", m.cells[0].value_or("")},
                                        {"body", m.cells[1].value_or("")},
                                        {"iv", m.cells[2].value_or("")},
                                        {"created_at", m.cells[3].value_or("")}});
        }
        json::array wrapped;
        for (const auto& k : keys.rows) {
            wrapped.push_back(json::object{{"wrapped_by", k.cells[0].value_or("")},
                                           {"blob", k.cells[1].value_or("")},
                                           {"iv", k.cells[2].value_or("")},
                                           {"generation", std::stoi(*k.cells[3])}});
        }
        conversations.push_back(json::object{{"id", cid},
                                             {"kind", row.cells[1].value_or("dm")},
                                             {"title", row.cells[2].value_or("")},
                                             {"created_at", row.cells[3].value_or("")},
                                             {"messages", msgs},
                                             {"keys", wrapped}});
    }
    out["conversations"] = conversations;
    co_return json::serialize(out);
}

// Playlists reference tracks by name: a restore re-commits files with fresh
// node ids, so ids would be dead on arrival. Empty when the space has none.
net::awaitable<std::string> audio_playlists_json(db::pool& pool, const std::string& sid) {
    const auto lists = co_await pool.query(
        "SELECT p.id::text, p.name FROM audio_playlists p WHERE p.space_id = $1::uuid "
        "ORDER BY p.name, p.id",
        {sid});
    if (lists.rows.empty()) {
        co_return "";
    }
    json::array out;
    for (const auto& list : lists.rows) {
        const auto items = co_await pool.query(
            "SELECT n.name FROM audio_playlist_items i JOIN nodes n ON n.id = i.node_id "
            "WHERE i.playlist_id = $1::uuid ORDER BY i.position",
            {*list.cells[0]});
        json::array tracks;
        for (const auto& item : items.rows) {
            tracks.push_back(json::value{*item.cells[0]});
        }
        out.push_back(
            json::object{{"name", list.cells[1].value_or("")}, {"tracks", std::move(tracks)}});
    }
    co_return json::serialize(
        json::object{{"format", "ether-audio-playlists"}, {"playlists", std::move(out)}});
}

net::awaitable<backup_plan> build_plan(db::pool& pool, const auth::user& actor) {
    auto spaces =
        co_await pool.query("SELECT id::text, name, kind FROM spaces WHERE owner_id = $1::uuid "
                            "AND deleted_at IS NULL ORDER BY created_at",
                            {actor.id});
    backup_plan plan;
    json::array manifest_spaces;
    int index = 0;
    for (const auto& row : spaces.rows) {
        const std::string sid = *row.cells[0];
        const std::string name = *row.cells[1];
        const std::string kind = *row.cells[2];
        space_plan sp;
        sp.name = name;
        sp.kind = kind;
        sp.zip_prefix = std::format("spaces/{:02}-{}", index, zip::safe_name(name));
        auto grants = co_await pool.query(
            "SELECT u.username::text, g.role FROM grants g JOIN users u ON u.id = g.principal_id "
            "WHERE g.space_id = $1::uuid AND g.principal_type = 'user' AND g.node_id IS NULL",
            {sid});
        for (const auto& g : grants.rows) {
            sp.grants.push_back(json::object{{"username", g.cells[0].value_or("")},
                                             {"role", g.cells[1].value_or("")}});
        }
        if (kind == "files" || kind == "gallery" || kind == "office" || kind == "diagrams" ||
            kind == "audio") {
            sp.items = co_await file_items(pool, sid, sp.zip_prefix);
            if (kind == "audio") {
                const std::string playlists = co_await audio_playlists_json(pool, sid);
                if (!playlists.empty()) {
                    plan_item item;
                    item.name = sp.zip_prefix + "/playlists.json";
                    item.text = std::move(playlists);
                    sp.items.push_back(std::move(item));
                }
            }
        } else if (kind == "board") {
            plan_item item;
            item.name = std::format("data/{}-board.md", zip::safe_name(name));
            item.text = co_await board_markdown(pool, sid, name);
            sp.items.push_back(std::move(item));
        } else if (kind == "calendar") {
            plan_item item;
            item.name = std::format("data/{}-calendar.ics", zip::safe_name(name));
            item.text = co_await calendar_ics(pool, sid);
            sp.items.push_back(std::move(item));
        } else if (kind == "recipe") {
            plan_item item;
            item.name = std::format("data/{}-recipes.json", zip::safe_name(name));
            item.text = co_await recipes_json(pool, sid);
            sp.items.push_back(std::move(item));
        } else if (kind == "contacts") {
            plan_item item;
            item.name = std::format("data/{}-contacts.json", zip::safe_name(name));
            item.text = co_await contacts_json(pool, sid);
            sp.items.push_back(std::move(item));
        }
        plan.spaces.push_back(std::move(sp));
        manifest_spaces.push_back(json::object{{"name", name},
                                               {"kind", kind},
                                               {"zip_prefix", plan.spaces.back().zip_prefix},
                                               {"grants", plan.spaces.back().grants}});
        ++index;
    }
    if (const std::string vault_text = co_await sealed_vault_json(pool, actor);
        !vault_text.empty()) {
        plan.account.push_back(
            plan_item{.name = "sealed/vault.json", .text = std::move(vault_text)});
    }
    if (const std::string chat_text = co_await sealed_chat_json(pool, actor); !chat_text.empty()) {
        plan.account.push_back(plan_item{.name = "sealed/chat.json", .text = std::move(chat_text)});
    }
    json::object manifest{
        {"format", 1},
        {"created_at", date_compact()},
        {"account", json::object{{"username", actor.username}, {"email", actor.email}}},
        {"spaces", manifest_spaces}};
    plan.manifest_text = json::serialize(manifest);
    co_return plan;
}

// Streams plan items through the zip writer: one next() per entry plus the
// central directory at the end. File content is read chunk-by-chunk from the
// store; each file is buffered whole (v1 limit, matches quota-sized files).
class archive_source : public http::body_source {
  public:
    archive_source(backup_plan plan, store::store& storage)
        : plan_{std::move(plan)}, storage_{storage} {
        std::set<std::string> seen;
        const auto push = [&](const plan_item& item) {
            if (seen.insert(item.name).second) {
                items_.push_back(&item);
            }
        };
        for (const auto& sp : plan_.spaces) {
            for (const auto& item : sp.items) {
                push(item);
            }
        }
        for (const auto& item : plan_.account) {
            push(item);
        }
    }

    net::awaitable<std::optional<std::vector<std::byte>>> next() override {
        if (done_) {
            co_return std::nullopt;
        }
        if (manifest_sent_) {
            done_ = true;
            co_return writer_.finish();
        }
        const plan_item* item = cursor_ < items_.size() ? items_[cursor_++] : nullptr;
        if (item == nullptr) {
            manifest_sent_ = true;
            co_return writer_.add("manifest.json", std::string_view{plan_.manifest_text});
        }
        if (!item->is_file) {
            co_return writer_.add(item->name, std::string_view{item->text});
        }
        std::vector<std::byte> body;
        body.reserve(static_cast<std::size_t>(item->size));
        for (const auto& hash : item->hashes) {
            auto chunk = co_await storage_.get(hash);
            body.insert(body.end(), chunk.begin(), chunk.end());
        }
        co_return writer_.add(item->name, std::span<const std::byte>{body});
    }

    // DANGER: items_ holds pointers into plan_, which is a member declared
    // before items_ — moving the source after construction would invalidate
    // them. The source is created in place and never moved.
    std::vector<const plan_item*> items_;
    std::size_t cursor_{0};
    backup_plan plan_;
    store::store& storage_;
    zip::writer writer_;
    bool manifest_sent_{false};
    bool done_{false};
};

} // namespace

net::awaitable<http::response> make_archive(db::pool& pool, store::store& storage,
                                            const auth::user& actor) {
    auto plan = co_await build_plan(pool, actor);
    http::response_base head{http::status::ok, 11};
    head.set(http::field::content_type, "application/zip");
    head.set(http::field::content_disposition,
             std::format("attachment; filename=\"ether-backup-{}-{}.zip\"",
                         zip::safe_name(actor.username), date_compact()));
    co_return http::response::streamed(std::move(head),
                                       std::make_unique<archive_source>(std::move(plan), storage));
}

namespace {

struct span_chunk {
    std::string hash;
    std::uint64_t offset{0};
    std::uint64_t size{0};
};

// The hash lands in an object-store path: only the BLAKE3 shape qualifies.
bool hex_hash_ok(const std::string& hash) {
    if (hash.size() != 64) {
        return false;
    }
    for (const char c : hash) {
        const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        if (!hex) {
            return false;
        }
    }
    return true;
}

// Parsed {"size", "chunks":[{hash,size,offset}]} of an uploaded backup.
net::awaitable<std::expected<std::vector<span_chunk>, std::string>>
parse_upload_manifest(const json::object& body, std::uint64_t& total_out) {
    const auto* size_field = body.if_contains("size");
    const auto* chunks_field = body.if_contains("chunks");
    if (size_field == nullptr || !size_field->is_int64() || chunks_field == nullptr ||
        !chunks_field->is_array()) {
        co_return std::unexpected("body needs {size, chunks:[{hash,size,offset}]}");
    }
    const std::uint64_t total = static_cast<std::uint64_t>(size_field->as_int64());
    std::vector<span_chunk> chunks;
    std::uint64_t covered = 0;
    for (const auto& chunk : chunks_field->as_array()) {
        if (!chunk.is_object()) {
            co_return std::unexpected("chunk entries must be objects");
        }
        const auto& obj = chunk.as_object();
        const auto* hash = obj.if_contains("hash");
        const auto* size = obj.if_contains("size");
        const auto* offset = obj.if_contains("offset");
        if (hash == nullptr || !hash->is_string() || size == nullptr || !size->is_int64() ||
            offset == nullptr || !offset->is_int64()) {
            co_return std::unexpected("chunk entries need {hash,size,offset}");
        }
        span_chunk span;
        span.hash = std::string{hash->as_string()};
        // Every field is attacker-chosen: negatives would wrap unsigned.
        if (size->as_int64() < 0 || offset->as_int64() < 0) {
            co_return std::unexpected("chunk size and offset must be non-negative");
        }
        span.size = static_cast<std::uint64_t>(size->as_int64());
        span.offset = static_cast<std::uint64_t>(offset->as_int64());
        if (!hex_hash_ok(span.hash)) {
            co_return std::unexpected("chunk hash must be 64 hex characters");
        }
        if (span.offset != covered) {
            co_return std::unexpected("chunk offsets must tile the archive with no gaps");
        }
        if (span.size > std::numeric_limits<std::uint64_t>::max() - covered) {
            co_return std::unexpected("chunk manifest overflows the declared size");
        }
        covered += span.size;
        chunks.push_back(std::move(span));
    }
    if (covered != total || total == 0) {
        co_return std::unexpected("chunk manifest does not cover the declared size");
    }
    total_out = total;
    co_return chunks;
}

} // namespace

net::awaitable<json::object> restore(db::pool& pool, store::store& storage, const auth::user& actor,
                                     const json::object& body) {
    std::uint64_t total = 0;
    auto chunks = co_await parse_upload_manifest(body, total);
    if (!chunks.has_value()) {
        throw http::http_error{http::status::bad_request, "Invalid backup manifest",
                               chunks.error()};
    }
    // Possession gate before any fetch: the manifest is client-supplied, and a
    // known hash must not assemble foreign bytes into this user's archive.
    {
        std::vector<std::string> hashes;
        hashes.reserve(chunks->size());
        for (const auto& span : *chunks) {
            hashes.push_back(span.hash);
        }
        if (!(co_await may_reference_chunks(pool, actor.id, hashes))) {
            throw http::http_error{http::status::bad_request, "Unknown chunk",
                                   "manifest references chunks this account does not hold"};
        }
    }

    // read_at over the chunk tiling: caches the last chunk fetched.
    auto cache = std::make_shared<std::pair<std::size_t, std::vector<std::byte>>>(
        std::numeric_limits<std::size_t>::max(), std::vector<std::byte>{});
    const auto spans = std::make_shared<std::vector<span_chunk>>(std::move(*chunks));
    const zip::reader::read_at fetch =
        [spans, cache, &storage](std::uint64_t offset,
                                 std::uint32_t length) -> net::awaitable<std::vector<std::byte>> {
        std::vector<std::byte> out;
        out.reserve(length);
        std::uint64_t remaining = length;
        while (remaining > 0) {
            std::size_t idx = 0;
            while (idx < spans->size() && (*spans)[idx].offset + (*spans)[idx].size <= offset) {
                ++idx;
            }
            if (idx >= spans->size()) {
                throw http::http_error{http::status::bad_request, "Backup read out of range"};
            }
            const span_chunk& span = (*spans)[idx];
            if (cache->first != idx) {
                cache->second = co_await storage.get(span.hash);
                cache->first = idx;
            }
            // span.size comes from the client's manifest; only the stored
            // chunk's real length may bound reads here, or a declared size
            // walks the pointer past the buffer (crash / heap disclosure).
            const std::uint64_t real = cache->second.size();
            if (span.size != real) {
                throw http::http_error{http::status::bad_request, "Backup chunk size mismatch",
                                       "manifest span size does not match the stored chunk"};
            }
            const std::uint64_t within = offset - span.offset;
            if (within >= real) {
                throw http::http_error{http::status::bad_request, "Backup read out of range"};
            }
            const std::uint64_t take = std::min<std::uint64_t>(remaining, real - within);
            const auto* base = cache->second.data() + within;
            out.insert(out.end(), base, base + take);
            offset += take;
            remaining -= take;
        }
        co_return out;
    };

    auto parsed = co_await zip::reader::parse(fetch, total);
    if (!parsed.has_value()) {
        throw http::http_error{http::status::bad_request, "Not an ether backup", parsed.error()};
    }
    const zip::reader& archive = *parsed;

    const zip::entry* manifest_entry = nullptr;
    for (const auto& e : archive.entries()) {
        if (e.name == "manifest.json") {
            manifest_entry = &e;
            break;
        }
    }
    if (manifest_entry == nullptr) {
        throw http::http_error{http::status::bad_request, "Not an ether backup",
                               "manifest.json missing"};
    }
    auto manifest_bytes = co_await archive.entry_data(*manifest_entry);
    if (!manifest_bytes.has_value()) {
        throw http::http_error{http::status::bad_request, "Corrupt backup", manifest_bytes.error()};
    }
    boost::system::error_code ec;
    const auto manifest =
        json::parse(std::string_view{reinterpret_cast<const char*>(manifest_bytes->data()),
                                     manifest_bytes->size()},
                    ec);
    if (ec || !manifest.is_object()) {
        throw http::http_error{http::status::bad_request, "Not an ether backup",
                               "manifest.json is not valid JSON"};
    }
    const auto& manifest_obj = manifest.as_object();
    const auto* format = manifest_obj.if_contains("format");
    if (format == nullptr || !format->is_int64() || format->as_int64() != 1) {
        throw http::http_error{http::status::bad_request, "Unsupported backup",
                               "unknown backup format"};
    }
    const auto* manifest_spaces = manifest_obj.if_contains("spaces");
    if (manifest_spaces == nullptr || !manifest_spaces->is_array()) {
        throw http::http_error{http::status::bad_request, "Not an ether backup",
                               "manifest has no spaces"};
    }

    constexpr std::uint64_t kMaxEntryBytes = 1024ull * 1024 * 1024; // v1 whole-file limit
    json::array created;
    json::array notes;
    std::map<std::string, std::string> folder_nodes; // path -> node id

    const auto ensure_dir = [&](auto&& self, std::string_view sid,
                                const std::string& path) -> net::awaitable<std::string> {
        if (path.empty()) {
            co_return std::string{}; // space root
        }
        if (const auto found = folder_nodes.find(path); found != folder_nodes.end()) {
            co_return found->second;
        }
        const auto slash = path.rfind('/');
        const std::string parent = slash == std::string::npos ? "" : path.substr(0, slash);
        const std::string name = slash == std::string::npos ? path : path.substr(slash + 1);
        const std::string parent_id = co_await self(self, sid, parent);
        const auto made = co_await mkdir(pool, actor, sid,
                                         parent_id.empty() ? std::optional<std::string>{}
                                                           : std::optional<std::string>{parent_id},
                                         name);
        folder_nodes.emplace(path, made.id);
        co_return made.id;
    };

    for (const auto& space_value : manifest_spaces->as_array()) {
        if (!space_value.is_object()) {
            continue;
        }
        const auto& space_obj = space_value.as_object();
        const auto* name = space_obj.if_contains("name");
        const auto* kind = space_obj.if_contains("kind");
        const auto* prefix = space_obj.if_contains("zip_prefix");
        if (name == nullptr || !name->is_string() || kind == nullptr || !kind->is_string() ||
            prefix == nullptr || !prefix->is_string()) {
            continue;
        }
        const std::string space_name = std::string{name->as_string()};
        const std::string space_kind = std::string{kind->as_string()};
        const std::string zip_prefix = std::string{prefix->as_string()};

        const bool node_kind = space_kind == "files" || space_kind == "gallery" ||
                               space_kind == "office" || space_kind == "diagrams" ||
                               space_kind == "audio";
        const std::string restore_name =
            std::format("Restored {} ({})", space_name, date_compact());
        const auto space =
            co_await create_space(pool, actor, restore_name, node_kind ? space_kind : "files");
        folder_nodes.clear();
        std::int64_t files = 0;
        std::int64_t bytes = 0;
        // Playlists come back by track name, so the restore remembers what it
        // committed and rehydrates the lists once every file exists.
        std::optional<std::string> playlists_json;
        std::vector<std::pair<std::string, std::string>> committed; // name -> node id
        if (!node_kind) {
            notes.push_back(json::value{std::format(
                "{} space \"{}\" restored as documents in a files space", space_kind, space_name)});
        }
        for (const auto& entry : archive.entries()) {
            if (entry.name.size() <= zip_prefix.size() + 1 ||
                !entry.name.starts_with(zip_prefix + "/")) {
                continue;
            }
            const std::string rel = entry.name.substr(zip_prefix.size() + 1);
            if (rel.empty() || rel.ends_with('/')) {
                continue;
            }
            if (entry.size > kMaxEntryBytes) {
                notes.push_back(
                    json::value{std::format("skipped {} ({} bytes exceeds the 1 GiB restore "
                                            "limit)",
                                            rel, entry.size)});
                continue;
            }
            auto data = co_await archive.entry_data(entry);
            if (!data.has_value()) {
                throw http::http_error{http::status::bad_request, "Corrupt backup", data.error()};
            }
            const auto slash = rel.rfind('/');
            const std::string parent_path = slash == std::string::npos ? "" : rel.substr(0, slash);
            const std::string file_name = slash == std::string::npos ? rel : rel.substr(slash + 1);
            const std::string parent_id = co_await ensure_dir(ensure_dir, space.id, parent_path);

            if (space_kind == "audio" && file_name == "playlists.json") {
                playlists_json = std::string{data->begin(), data->end()};
                continue;
            }
            auto stored = co_await storage.put(std::span<const std::byte>{*data});
            // The chunks were stored server-side on the actor's behalf;
            // record possession or commit's gate would refuse them.
            {
                std::vector<std::string> chunk_hashes;
                chunk_hashes.reserve(stored.chunks.size());
                for (const auto& chunk : stored.chunks) {
                    chunk_hashes.push_back(chunk.hash_hex);
                }
                co_await record_chunk_uploads(pool, actor.id, chunk_hashes);
            }
            commit_request req;
            req.name = file_name;
            if (!parent_id.empty()) {
                req.parent_id = parent_id;
            }
            std::uint64_t offset = 0;
            for (const auto& chunk : stored.chunks) {
                req.chunks.push_back(manifest_chunk{
                    .hash_hex = chunk.hash_hex, .size = chunk.plain_size, .offset = offset});
                offset += chunk.plain_size;
            }
            req.size = offset;
            const auto done = co_await commit(pool, actor, space.id, req);
            if (space_kind == "audio") {
                // Covers and durations are derived from the file bytes;
                // re-extracting them is what makes a restored library whole.
                co_await index_audio_meta(pool, storage, actor, space.id, done.node);
                committed.emplace_back(file_name, done.node.id);
            }
            ++files;
            bytes += static_cast<std::int64_t>(offset);
        }
        created.push_back(json::object{{"name", restore_name},
                                       {"kind", node_kind ? space_kind : "files"},
                                       {"files", files},
                                       {"bytes", bytes}});

        if (playlists_json.has_value()) {
            const auto doc = json::parse(*playlists_json, {});
            if (doc.is_object()) {
                const auto& obj = doc.as_object();
                if (const auto* lists = obj.if_contains("playlists");
                    lists != nullptr && lists->is_array()) {
                    for (const auto& entry : lists->as_array()) {
                        if (!entry.is_object()) {
                            continue;
                        }
                        const auto& pl = entry.as_object();
                        const auto* pl_name = pl.if_contains("name");
                        const auto* pl_tracks = pl.if_contains("tracks");
                        if (pl_name == nullptr || !pl_name->is_string() || pl_tracks == nullptr ||
                            !pl_tracks->is_array()) {
                            continue;
                        }
                        const auto list = co_await audio_playlist_create(pool, actor, space.id,
                                                                         pl_name->get_string());
                        std::vector<std::string> ids;
                        for (const auto& track_name : pl_tracks->as_array()) {
                            if (!track_name.is_string()) {
                                continue;
                            }
                            const std::string wanted = std::string{track_name.get_string()};
                            const auto found =
                                std::ranges::find_if(committed, [&wanted](const auto& pair) {
                                    return pair.first == wanted;
                                });
                            if (found == committed.end()) {
                                notes.push_back(json::value{std::format(
                                    "playlist \"{}\": track \"{}\" was not in the backup",
                                    pl_name->get_string().c_str(), wanted)});
                                continue;
                            }
                            ids.push_back(found->second);
                        }
                        if (!ids.empty()) {
                            co_await audio_playlist_put(pool, actor, space.id, list.id,
                                                        std::nullopt, ids);
                        }
                    }
                }
            }
        }
    }

    // Account-level sealed/data entries land in their own files space so a
    // restore never silently drops anything.
    bool account_space = false;
    std::string account_sid;
    std::int64_t account_files = 0;
    for (const auto& entry : archive.entries()) {
        if (!entry.name.starts_with("sealed/") && !entry.name.starts_with("data/")) {
            continue;
        }
        if (entry.name.size() <= 5 || entry.name.ends_with('/')) {
            continue;
        }
        if (!account_space) {
            const auto space = co_await create_space(
                pool, actor, std::format("Restored account data ({})", date_compact()), "files");
            account_sid = space.id;
            account_space = true;
            notes.push_back(
                json::value{"sealed vault/chat blobs and exported documents restored as files; "
                            "the vault and chat import them manually"});
        }
        auto data = co_await archive.entry_data(entry);
        if (!data.has_value()) {
            continue;
        }
        const std::string name = entry.name.substr(entry.name.find('/') + 1);
        auto stored = co_await storage.put(std::span<const std::byte>{*data});
        {
            std::vector<std::string> chunk_hashes;
            chunk_hashes.reserve(stored.chunks.size());
            for (const auto& chunk : stored.chunks) {
                chunk_hashes.push_back(chunk.hash_hex);
            }
            co_await record_chunk_uploads(pool, actor.id, chunk_hashes);
        }
        commit_request req;
        req.name = name;
        std::uint64_t offset = 0;
        for (const auto& chunk : stored.chunks) {
            req.chunks.push_back(manifest_chunk{
                .hash_hex = chunk.hash_hex, .size = chunk.plain_size, .offset = offset});
            offset += chunk.plain_size;
        }
        req.size = offset;
        co_await commit(pool, actor, account_sid, req);
        ++account_files;
    }
    if (account_space) {
        created.push_back(json::object{
            {"name", "account data"}, {"kind", "files"}, {"files", account_files}, {"bytes", 0}});
    }

    co_return json::object{{"created", created}, {"notes", notes}};
}

} // namespace ether::sync::backup
