// Audio space domain: one shared transport per space that editors drive and
// listeners follow. The transport row is the single source of truth — every
// client extrapolates position from updated_at, so a control action is one
// write (bumped through the journal NOTIFY) and no heartbeat traffic. Tracks
// are ordinary nodes; audio_meta only carries their measured durations.
#include "ether/sync/repo.hpp"
#include "repo_shared.hpp"

#include <ether/http/problem.hpp>

#include <boost/json.hpp>

#include <chrono>
#include <optional>
#include <spdlog/spdlog.h>
#include <string>
#include <string_view>
#include <vector>

namespace ether::sync {

namespace db = ether::db;
namespace http = ether::http;
namespace json = boost::json;

namespace {

// What the player accepts as a track. Browsers play these directly; the
// server never transcodes.
constexpr std::string_view kAudioExts[] = {".mp3",  ".m4a", ".m4b",  ".aac",  ".ogg", ".oga",
                                           ".opus", ".wav", ".flac", ".webm", ".weba"};

bool audio_extension(std::string_view name) {
    for (const auto ext : kAudioExts) {
        if (name.size() >= ext.size() && name.substr(name.size() - ext.size()) == ext) {
            return true;
        }
    }
    return false;
}

// The SQL side of the same list, for the advance query's candidate filter.
std::string audio_ext_regex() {
    std::string out = "\\.(mp3|m4a|m4b|aac|ogg|oga|opus|wav|flac|webm|weba)$";
    return out;
}

// The player routes live in audio spaces only: a wrong kind is a 400 (the
// space exists, the feature doesn't), a missing one a 404. Returns the role
// so callers don't re-resolve it to learn can_edit.
net::awaitable<access_role> require_audio_space(db::pool& pool, const auth::user& actor,
                                                std::string_view sid, access_role minimum) {
    require_uuid(sid);
    const auto rows = co_await pool.query(
        "SELECT kind FROM spaces WHERE id = $1::uuid AND deleted_at IS NULL", {std::string{sid}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Space not found"};
    }
    if (rows.rows[0].cells[0].value_or("") != "audio") {
        throw http::http_error{http::status::bad_request, "Not an audio space",
                               "the player lives in audio spaces only"};
    }
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < minimum) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    co_return role;
}

constexpr std::int64_t kMaxPositionMs = 86399000; // a day minus a hair; the CHECK agrees

// The shape both the routes and the journal NOTIFY carry — listeners apply
// this object verbatim, so it must stay identical in both paths.
json::object player_json(const audio_player_state& s) {
    json::object out{{"node_id", s.node_id.empty() ? json::value{} : json::value{s.node_id}},
                     {"position_ms", s.position_ms},
                     {"playing", s.playing},
                     {"version", s.version},
                     {"updated_at_ms", s.updated_at_ms},
                     {"server_now_ms", s.server_now_ms},
                     {"duration_ms", s.duration_ms}};
    return out;
}

audio_player_state parse_player_row(const db::row& row, bool can_edit) {
    audio_player_state out;
    out.node_id = row.cells[0].value_or("");
    out.position_ms = row.cells[1].has_value() ? std::stoll(*row.cells[1]) : 0;
    out.playing = row.cells[2].has_value() && *row.cells[2] == "1";
    out.version = row.cells[3].has_value() ? std::stoll(*row.cells[3]) : 0;
    out.updated_at_ms = row.cells[4].has_value() ? std::stoll(*row.cells[4]) : 0;
    out.duration_ms = row.cells[5].has_value() ? std::stoll(*row.cells[5]) : 0;
    out.server_now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    out.can_edit = can_edit;
    // A deleted current track leaves node_id NULL until the advance loop
    // notices; reads report a stopped player rather than a ghost position.
    if (out.node_id.empty()) {
        out.playing = false;
        out.position_ms = 0;
    }
    return out;
}

constexpr const char* kPlayerSelect =
    "SELECT p.node_id::text, p.position_ms::text, p.playing::int, p.version::text, "
    "(EXTRACT(EPOCH FROM p.updated_at) * 1000)::bigint::text, COALESCE(am.duration_ms, 0)::text "
    "FROM audio_player p LEFT JOIN audio_meta am ON am.node_id = p.node_id "
    "WHERE p.space_id = $1::uuid";

// Works on a pool (plain reads) and a session (inside transactions); both
// expose the same query() surface.
template <typename Queryable>
net::awaitable<audio_player_state> read_player(Queryable& q, const std::string& sid,
                                               bool can_edit) {
    auto rows = co_await q.query(kPlayerSelect, {sid});
    audio_player_state out;
    if (rows.rows.empty()) {
        // No row yet: a stopped player at version 0 — writes expect that.
        out.server_now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count();
        out.can_edit = can_edit;
    } else {
        out = parse_player_row(rows.rows[0], can_edit);
    }
    co_return out;
}

// Writes the NOTIFY inside the same transaction as the change, so listeners
// never see a state the database doesn't have. Payload: player:<sid>:<json>
// (the notifier routes the prefix; the JSON rides the space's WS channel).
net::awaitable<void> notify_player(db::session& tx, const std::string& sid,
                                   const audio_player_state& state) {
    json::object payload{{"player", player_json(state)}};
    co_await tx.query("SELECT pg_notify('ether_journal', $1)",
                      {"player:" + sid + ":" + json::serialize(payload)});
}

} // namespace

json::object audio_player_state_json(const audio_player_state& s) {
    json::object out = player_json(s);
    out["can_edit"] = s.can_edit;
    return out;
}

net::awaitable<std::vector<audio_track>> audio_tracks(db::pool& pool, const auth::user& actor,
                                                      std::string_view sid) {
    co_await require_audio_space(pool, actor, sid, access_role::viewer);
    // Live audio files across the whole space: the walk stops at trashed
    // folders, so tracks under them drop off the list with their folder.
    const auto rows = co_await pool.query(
        R"(WITH RECURSIVE live AS (
             SELECT id FROM nodes
               WHERE space_id = $1::uuid AND deleted_at IS NULL AND parent_id IS NULL
             UNION ALL
             SELECT n.id FROM nodes n JOIN live l ON n.parent_id = l.id
               WHERE n.deleted_at IS NULL
           )
           SELECT n.id::text, n.name, COALESCE(v.size, 0)::text, COALESCE(am.duration_ms, 0)::text
           FROM nodes n
           JOIN live ON live.id = n.id
           LEFT JOIN versions v ON v.id = n.current_version_id
           LEFT JOIN audio_meta am ON am.node_id = n.id
           WHERE NOT n.is_dir
           ORDER BY n.name, n.id)",
        {std::string{sid}});
    std::vector<audio_track> out;
    out.reserve(rows.rows.size());
    for (const auto& row : rows.rows) {
        if (!audio_extension(row.cells[1].value_or(""))) {
            continue;
        }
        out.push_back(
            audio_track{.id = *row.cells[0],
                        .name = *row.cells[1],
                        .size = row.cells[2].has_value() ? std::stoll(*row.cells[2]) : 0,
                        .duration_ms = row.cells[3].has_value() ? std::stoll(*row.cells[3]) : 0});
    }
    co_return out;
}

net::awaitable<audio_player_state> get_audio_player(db::pool& pool, const auth::user& actor,
                                                    std::string_view sid) {
    const bool can_edit = (co_await require_audio_space(pool, actor, sid, access_role::viewer)) >=
                          access_role::editor;
    co_return co_await read_player(pool, std::string{sid}, can_edit);
}

net::awaitable<audio_player_state> set_audio_player(db::pool& pool, const auth::user& actor,
                                                    std::string_view sid,
                                                    const std::optional<std::string>& node_id,
                                                    std::int64_t position_ms, bool playing,
                                                    std::int64_t expected_version) {
    co_await require_audio_space(pool, actor, sid, access_role::editor);
    if (position_ms < 0 || position_ms > kMaxPositionMs) {
        throw http::http_error{http::status::bad_request, "Invalid position"};
    }
    if (node_id.has_value()) {
        require_uuid(*node_id);
        const node_info node = co_await fetch_node(pool, *node_id);
        if (node.space_id != sid || node.is_dir || node.trashed ||
            co_await under_trashed_ancestor(pool, node)) {
            throw http::http_error{http::status::bad_request, "Invalid track",
                                   "the track must be a live file of this space"};
        }
        if (!audio_extension(node.name)) {
            throw http::http_error{http::status::bad_request, "Not an audio file"};
        }
    }

    const std::string sid_str{sid};
    audio_player_state written;
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        // Optimistic concurrency: the write lands only on the version the
        // editor saw; a racing control bumps version first and this editor
        // gets a 409 to snap against. An absent row is version 0.
        auto res = co_await tx.query(
            node_id.has_value()
                ? "UPDATE audio_player SET node_id = $2::uuid, position_ms = $3, "
                  "playing = $4, version = version + 1, updated_at = now(), "
                  "updated_by = $5::uuid WHERE space_id = $1::uuid AND version = $6"
                : "UPDATE audio_player SET node_id = NULL, position_ms = $3, "
                  "playing = $4, version = version + 1, updated_at = now(), "
                  "updated_by = $5::uuid WHERE space_id = $1::uuid AND version = $6",
            {sid_str, node_id, std::to_string(position_ms), playing ? "t" : "f", actor.id,
             std::to_string(expected_version)});
        if (res.affected == 0) {
            const auto absent = co_await tx.query(
                "SELECT 1 FROM audio_player WHERE space_id = $1::uuid", {sid_str});
            if (absent.rows.empty() && expected_version == 0) {
                // First control ever: create the row. A racing insert lands
                // first on the primary key — that is the same 409.
                try {
                    co_await tx.query(
                        "INSERT INTO audio_player (space_id, node_id, position_ms, playing, "
                        "version, updated_by) VALUES ($1::uuid, $2::uuid, $3, $4, 1, $5::uuid)",
                        {sid_str, node_id, std::to_string(position_ms), playing ? "t" : "f",
                         actor.id});
                } catch (const db::error& err) {
                    if (err.sqlstate() == "23505") {
                        throw http::http_error{http::status::conflict, "Player changed",
                                               "another control landed first"};
                    }
                    throw;
                }
            } else {
                throw http::http_error{http::status::conflict, "Player changed",
                                       "another control landed first — reload the state"};
            }
        }
        written = co_await read_player(tx, sid_str, true);
        co_await notify_player(tx, sid_str, written);
        co_return;
    });
    co_return written;
}

net::awaitable<void> set_audio_duration(db::pool& pool, const auth::user& actor,
                                        std::string_view nid, std::int64_t duration_ms) {
    require_uuid(nid);
    const node_info node = co_await fetch_node(pool, nid);
    // Durations are derived data any member may record: the uploader measures
    // at upload, the first visitor fills tray-synced files in lazily.
    if ((co_await role_on_node(pool, actor, node)) < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    if (duration_ms <= 0 || duration_ms >= 43200000) {
        throw http::http_error{http::status::bad_request, "Invalid duration"};
    }
    const auto kind = co_await pool.query(
        "SELECT kind FROM spaces WHERE id = $1::uuid AND deleted_at IS NULL", {node.space_id});
    if (kind.rows.empty() || kind.rows[0].cells[0].value_or("") != "audio") {
        throw http::http_error{http::status::bad_request, "Not an audio space"};
    }
    co_await pool.query(
        "INSERT INTO audio_meta (node_id, space_id, duration_ms, measured_by) "
        "VALUES ($1::uuid, $2::uuid, $3, $4::uuid) "
        "ON CONFLICT (node_id) DO UPDATE SET duration_ms = $3, measured_by = $4::uuid, "
        "updated_at = now()",
        {node.id, node.space_id, std::to_string(duration_ms), actor.id});
}

net::awaitable<int> advance_audio_players(db::pool& pool) {
    // Playing rows whose extrapolated position passed their track's duration
    // (plus a grace second so slow readers never skip the tail). One cheap
    // scan per tick; with no durations stored there is nothing to advance.
    const auto due = co_await pool.query(
        "SELECT p.space_id::text, p.node_id::text, p.version::text, p.position_ms::text, "
        "(EXTRACT(EPOCH FROM p.updated_at) * 1000)::bigint::text, am.duration_ms::text "
        "FROM audio_player p JOIN audio_meta am ON am.node_id = p.node_id "
        "WHERE p.playing AND p.node_id IS NOT NULL");
    int advanced = 0;
    const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count();
    for (const auto& row : due.rows) {
        const std::string sid = *row.cells[0];
        const std::string node = *row.cells[1];
        const std::int64_t version = std::stoll(*row.cells[2]);
        const std::int64_t position = std::stoll(*row.cells[3]);
        const std::int64_t updated = std::stoll(*row.cells[4]);
        const std::int64_t duration = std::stoll(*row.cells[5]);
        if (position + (now_ms - updated) < duration + 1500) {
            continue;
        }
        try {
            audio_player_state state;
            co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
                // The next track in the space's (name, id) order; none means
                // the list is over and the player stops. Version-guarded: an
                // editor's control in the same instant wins, this advance
                // becomes a no-op. Every parameter carries its cast — the
                // branches have different shapes, and an untyped or absent
                // marker leaves libpq unable to infer a type.
                const auto next_rows = co_await tx.query(
                    "SELECT n.id::text FROM nodes n WHERE n.space_id = $1::uuid "
                    "AND n.deleted_at IS NULL AND NOT n.is_dir "
                    "AND (n.name, n.id) > ((SELECT name FROM nodes WHERE id = $2::uuid), $2::uuid) "
                    "AND lower(n.name) ~ $3::text ORDER BY n.name, n.id LIMIT 1",
                    {sid, node, audio_ext_regex()});
                const bool has_next = !next_rows.rows.empty();
                const std::optional<std::string> next =
                    has_next ? std::optional{*next_rows.rows[0].cells[0]} : std::nullopt;
                const auto res =
                    has_next ? co_await tx.query(
                                   "UPDATE audio_player SET node_id = $2::uuid, position_ms = 0, "
                                   "playing = TRUE, version = version + 1, updated_at = now(), "
                                   "updated_by = NULL WHERE space_id = $1::uuid AND "
                                   "version = $3::bigint",
                                   {sid, next, std::to_string(version)})
                             : co_await tx.query(
                                   "UPDATE audio_player SET node_id = NULL, position_ms = 0, "
                                   "playing = FALSE, version = version + 1, updated_at = now(), "
                                   "updated_by = NULL WHERE space_id = $1::uuid AND "
                                   "version = $2::bigint",
                                   {sid, std::to_string(version)});
                if (res.affected == 0) {
                    co_return; // raced an editor; their state stands
                }
                state = co_await read_player(tx, sid, true);
                co_await notify_player(tx, sid, state);
            });
            if (state.version > 0) {
                advanced += 1;
            }
        } catch (const std::exception& err) {
            // A hiccup on one space must not stall the others; the next tick
            // retries it.
            spdlog::warn("audio advance failed for {}: {}", sid, err.what());
        }
    }
    co_return advanced;
}

} // namespace ether::sync
