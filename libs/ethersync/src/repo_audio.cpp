// Audio space domain: one shared transport per space that editors drive and
// listeners follow. The transport row is the single source of truth — every
// client extrapolates position from updated_at, so a control action is one
// write (bumped through the journal NOTIFY) and no heartbeat traffic. Tracks
// are ordinary nodes; audio_meta only carries their measured durations.
#include "ether/sync/repo.hpp"
#include "repo_shared.hpp"

#include <ether/content/hash.hpp>
#include <ether/core/version.hpp>
#include <ether/http/problem.hpp>
#include <ether/sync/scraper.hpp>

#include <boost/json.hpp>

#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <spdlog/spdlog.h>
#include <string>
#include <string_view>
#include <vector>

namespace ether::sync {

namespace db = ether::db;
namespace http = ether::http;
namespace json = boost::json;
namespace store = ether::store;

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

// Tag columns arrive as SQL integers-as-text or NULL for "absent"; 0 means
// the same thing on the C++ side.
int meta_int(const db::row& row, std::size_t i) {
    return row.cells[i].has_value() ? std::stoi(*row.cells[i]) : 0;
}

// Playlist titles clip like every other text column: bounded rows, no essays.
std::string clip_name(std::string_view name) {
    std::string_view trimmed = name;
    while (!trimmed.empty() && (trimmed.front() == ' ' || trimmed.front() == '\t')) {
        trimmed.remove_prefix(1);
    }
    while (!trimmed.empty() && (trimmed.back() == ' ' || trimmed.back() == '\t')) {
        trimmed.remove_suffix(1);
    }
    return std::string{trimmed.substr(0, 200)};
}

// The SQL side of the same list, for the advance query's candidate filter —
// derived from kAudioExts so the two cannot drift.
std::string audio_ext_regex() {
    std::string alts;
    for (const auto ext : kAudioExts) {
        if (!alts.empty()) {
            alts += '|';
        }
        alts += std::string{ext.substr(1)};
    }
    return std::string{"\\.("} + alts + ")$";
}

// Wrong kind = 400 (the space exists, the feature doesn't), missing = 404.
// Returns the role so callers don't re-resolve it to learn can_edit.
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
constexpr std::int64_t kMaxPlaylistPos = 1000000;
constexpr std::size_t kMaxPlaylistItems = 1000;

// The shape both the routes and the journal NOTIFY carry — listeners apply
// this object verbatim, so it must stay identical in both paths.
json::object player_json(const audio_player_state& s) {
    json::object out{
        {"node_id", s.node_id.empty() ? json::value{} : json::value{s.node_id}},
        {"position_ms", s.position_ms},
        {"playing", s.playing},
        {"version", s.version},
        {"updated_at_ms", s.updated_at_ms},
        {"server_now_ms", s.server_now_ms},
        {"duration_ms", s.duration_ms},
        {"playlist_id", s.playlist_id.empty() ? json::value{} : json::value{s.playlist_id}},
        {"playlist_pos", s.playlist_pos},
        {"repeat_mode", s.repeat_mode}};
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
    out.playlist_id = row.cells[6].value_or("");
    out.playlist_pos = row.cells[7].has_value() ? std::stoll(*row.cells[7]) : 0;
    out.repeat_mode = row.cells[8].value_or("off");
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
    "(EXTRACT(EPOCH FROM p.updated_at) * 1000)::bigint::text, COALESCE(am.duration_ms, 0)::text, "
    "COALESCE(p.playlist_id::text, ''), COALESCE(p.playlist_pos, 0)::text, p.repeat_mode "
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

// The NOTIFY rides the change's transaction, so listeners never see a state
// the database doesn't have. Payload: player:<sid>:<json>.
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
           SELECT n.id::text, n.name, COALESCE(v.size, 0)::text, COALESCE(am.duration_ms, 0)::text,
                  am.title, am.artist, am.album, am.album_artist, am.genre, am.codec,
                  COALESCE(am.track_no, 0)::text, COALESCE(am.disc_no, 0)::text,
                  COALESCE(am.year, 0)::text, COALESCE(am.bitrate_kbps, 0)::text,
                  COALESCE(am.sample_rate_hz, 0)::text, COALESCE(am.channels, 0)::text,
                  (am.cover_hash IS NOT NULL)::int::text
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
                        .duration_ms = row.cells[3].has_value() ? std::stoll(*row.cells[3]) : 0,
                        .title = row.cells[4].value_or(""),
                        .artist = row.cells[5].value_or(""),
                        .album = row.cells[6].value_or(""),
                        .album_artist = row.cells[7].value_or(""),
                        .genre = row.cells[8].value_or(""),
                        .codec = row.cells[9].value_or(""),
                        .track_no = meta_int(row, 10),
                        .disc_no = meta_int(row, 11),
                        .year = meta_int(row, 12),
                        .bitrate_kbps = meta_int(row, 13),
                        .sample_rate_hz = meta_int(row, 14),
                        .channels = meta_int(row, 15),
                        .has_cover = row.cells[16].value_or("0") == "1"});
    }
    co_return out;
}

net::awaitable<void> upsert_audio_meta(db::pool& pool, std::string_view nid, std::string_view sid,
                                       const ether::audio::audio_meta_data& meta) {
    require_uuid(nid);
    require_uuid(sid);
    // Covers live deduped per space; the meta row points at the shared hash.
    std::optional<std::string> cover_hash;
    if (!meta.cover.empty()) {
        cover_hash = store::to_hex(std::span<const std::byte>(store::hash_bytes(meta.cover)));
    }
    const auto opt_text = [](std::string_view text) -> std::optional<std::string> {
        return text.empty() ? std::nullopt : std::optional<std::string>{text};
    };
    const auto opt_int = [](int value) -> std::optional<std::string> {
        return value > 0 ? std::optional{std::to_string(value)} : std::nullopt;
    };
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        if (cover_hash.has_value()) {
            co_await tx.query(
                "INSERT INTO audio_covers (space_id, hash, data, mime) "
                "VALUES ($1::uuid, decode($2, 'hex'), decode($3, 'hex'), $4) "
                "ON CONFLICT (space_id, hash) DO UPDATE SET data = EXCLUDED.data, "
                "mime = EXCLUDED.mime",
                {std::string{sid}, *cover_hash, store::to_hex(meta.cover), meta.cover_mime});
        }
        co_await tx.query(
            "INSERT INTO audio_meta (node_id, space_id, duration_ms, measured_by, title, artist, "
            "album, album_artist, track_no, disc_no, year, genre, codec, bitrate_kbps, "
            "sample_rate_hz, channels, cover_hash, cover_mime) "
            "VALUES ($1::uuid, $2::uuid, $3, NULL, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, "
            "$14, $15, decode($16, 'hex'), $17) "
            "ON CONFLICT (node_id) DO UPDATE SET duration_ms = EXCLUDED.duration_ms, "
            "measured_by = NULL, title = EXCLUDED.title, artist = EXCLUDED.artist, "
            "album = EXCLUDED.album, album_artist = EXCLUDED.album_artist, "
            "track_no = EXCLUDED.track_no, disc_no = EXCLUDED.disc_no, year = EXCLUDED.year, "
            "genre = EXCLUDED.genre, codec = EXCLUDED.codec, bitrate_kbps = EXCLUDED.bitrate_kbps, "
            "sample_rate_hz = EXCLUDED.sample_rate_hz, channels = EXCLUDED.channels, "
            "cover_hash = EXCLUDED.cover_hash, cover_mime = EXCLUDED.cover_mime, updated_at = "
            "now()",
            {std::string{nid}, std::string{sid}, std::to_string(meta.duration_ms),
             opt_text(meta.title), opt_text(meta.artist), opt_text(meta.album),
             opt_text(meta.album_artist), opt_int(meta.track_no), opt_int(meta.disc_no),
             opt_int(meta.year), opt_text(meta.genre), opt_text(meta.codec),
             opt_int(meta.bitrate_kbps), opt_int(meta.sample_rate_hz), opt_int(meta.channels),
             cover_hash, opt_text(meta.cover_mime)});
    });
}

net::awaitable<audio_player_state> get_audio_player(db::pool& pool, const auth::user& actor,
                                                    std::string_view sid) {
    const bool can_edit = (co_await require_audio_space(pool, actor, sid, access_role::viewer)) >=
                          access_role::editor;
    co_return co_await read_player(pool, std::string{sid}, can_edit);
}

net::awaitable<audio_player_state>
set_audio_player(db::pool& pool, const auth::user& actor, std::string_view sid,
                 const std::optional<std::string>& node_id, std::int64_t position_ms, bool playing,
                 std::int64_t expected_version,
                 const std::optional<std::optional<std::string>>& playlist_id,
                 const std::optional<std::int64_t>& playlist_pos,
                 const std::optional<std::string>& repeat_mode) {
    co_await require_audio_space(pool, actor, sid, access_role::editor);
    if (position_ms < 0 || position_ms > kMaxPositionMs) {
        throw http::http_error{http::status::bad_request, "Invalid position"};
    }
    if (repeat_mode.has_value() && *repeat_mode != "off" && *repeat_mode != "all" &&
        *repeat_mode != "one") {
        throw http::http_error{http::status::bad_request, "Invalid repeat mode"};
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
    // Queue semantics (058): the field's presence decides. A string sets the
    // queue context (needs the item position); null clears it; an absent
    // field keeps whatever the room had — pause, seek and repeat writes carry
    // no queue fields and never detach the queue by accident. A manual pick
    // from the library sends playlist_id: null to leave the queue.
    bool queue_clear = false;
    bool queue_set = false;
    std::string queue_playlist;
    std::int64_t queue_pos = 0;
    if (playlist_id.has_value()) {
        if (playlist_id->has_value()) {
            if (!node_id.has_value()) {
                throw http::http_error{http::status::bad_request, "Invalid queue write",
                                       "queue context rides a track"};
            }
            if (!playlist_pos.has_value() || *playlist_pos < 0 || *playlist_pos > kMaxPlaylistPos) {
                throw http::http_error{http::status::bad_request, "Invalid queue position"};
            }
            queue_playlist = **playlist_id;
            queue_pos = *playlist_pos;
            queue_set = true;
        } else {
            queue_clear = true;
        }
    }
    if (queue_set) {
        require_uuid(queue_playlist);
        const auto playlist = co_await pool.query(
            "SELECT 1 FROM audio_playlists WHERE id = $1::uuid AND space_id = $2::uuid",
            {queue_playlist, std::string{sid}});
        if (playlist.rows.empty()) {
            throw http::http_error{http::status::bad_request, "Unknown playlist"};
        }
        const auto item = co_await pool.query(
            "SELECT 1 FROM audio_playlist_items WHERE playlist_id = $1::uuid AND position = $2",
            {queue_playlist, std::to_string(queue_pos)});
        if (item.rows.empty()) {
            throw http::http_error{http::status::bad_request, "Queue position not in playlist"};
        }
    }

    const std::string sid_str{sid};
    audio_player_state written;
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        // Optimistic concurrency: the write lands only on the version the
        // editor saw; a racing control bumps version first and this editor
        // gets a 409 to snap against. An absent row is version 0. repeat_mode
        // updates only when the field was sent (COALESCE keeps it otherwise).
        auto res = co_await tx.query(
            node_id.has_value()
                ? "UPDATE audio_player SET node_id = $2::uuid, position_ms = $3, "
                  "playing = $4, repeat_mode = COALESCE($5::text, repeat_mode), "
                  "version = version + 1, updated_at = now(), updated_by = $6::uuid "
                  "WHERE space_id = $1::uuid AND version = $7::bigint"
                : "UPDATE audio_player SET node_id = NULL, position_ms = $3, "
                  "playing = $4, repeat_mode = COALESCE($5::text, repeat_mode), "
                  "version = version + 1, updated_at = now(), updated_by = $6::uuid "
                  "WHERE space_id = $1::uuid AND version = $7::bigint",
            {sid_str, node_id, std::to_string(position_ms), playing ? "t" : "f", repeat_mode,
             actor.id, std::to_string(expected_version)});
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
        // Queue context lands after the transport write: the first UPDATE
        // holds the row lock until commit, so this stays race-free, and a
        // fresh row exists by now either way.
        if (queue_clear) {
            co_await tx.query("UPDATE audio_player SET playlist_id = NULL, playlist_pos = NULL "
                              "WHERE space_id = $1::uuid",
                              {sid_str});
        } else if (queue_set) {
            co_await tx.query("UPDATE audio_player SET playlist_id = $2::uuid, playlist_pos = $3 "
                              "WHERE space_id = $1::uuid",
                              {sid_str, queue_playlist, std::to_string(queue_pos)});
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
    // Playing rows whose extrapolated position passed their duration + grace
    // (so slow readers never skip the tail). One cheap scan per tick.
    const auto due = co_await pool.query(
        "SELECT p.space_id::text, p.node_id::text, p.version::text, p.position_ms::text, "
        "(EXTRACT(EPOCH FROM p.updated_at) * 1000)::bigint::text, am.duration_ms::text, "
        "p.repeat_mode, COALESCE(p.playlist_id::text, ''), COALESCE(p.playlist_pos, 0)::text "
        "FROM audio_player p JOIN audio_meta am ON am.node_id = p.node_id "
        // duration_ms = 0 = not measured yet: skip it (the web client fills
        // the real value in on first playback).
        "WHERE p.playing AND p.node_id IS NOT NULL AND am.duration_ms > 0");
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
        const std::string repeat = row.cells[6].value_or("off");
        const std::string playlist = row.cells[7].value_or("");
        const std::int64_t playlist_pos = std::stoll(row.cells[8].value_or("0"));
        if (position + (now_ms - updated) < duration + 1500) {
            continue;
        }
        try {
            audio_player_state state;
            co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
                // repeat_one restarts; a queue walks (repeat_all wraps, off
                // stops); no queue walks (name, id) order; none anywhere stops.
                // Version-guarded: a racing editor wins, this becomes a no-op.
                // Every parameter carries its cast — the branches have
                // different shapes, and an untyped marker leaves libpq
                // unable to infer a type.
                if (repeat == "one") {
                    const auto res = co_await tx.query(
                        "UPDATE audio_player SET position_ms = 0, playing = TRUE, "
                        "version = version + 1, updated_at = now(), updated_by = NULL "
                        "WHERE space_id = $1::uuid AND version = $2::bigint",
                        {sid, std::to_string(version)});
                    if (res.affected == 0) {
                        co_return; // raced an editor; their state stands
                    }
                } else if (!playlist.empty()) {
                    // Live items only: stored playlist_pos survives a trash,
                    // so gaps skip cleanly to whatever comes after.
                    std::string next;
                    std::int64_t next_pos = 0;
                    const auto after = co_await tx.query(
                        "SELECT i.node_id::text, i.position::text FROM audio_playlist_items i "
                        "JOIN nodes n ON n.id = i.node_id AND n.deleted_at IS NULL AND NOT "
                        "n.is_dir "
                        "WHERE i.playlist_id = $1::uuid AND i.position > $2 "
                        "ORDER BY i.position LIMIT 1",
                        {playlist, std::to_string(playlist_pos)});
                    if (!after.rows.empty()) {
                        next = *after.rows[0].cells[0];
                        next_pos = std::stoll(*after.rows[0].cells[1]);
                    } else if (repeat == "all") {
                        const auto wrap = co_await tx.query(
                            "SELECT i.node_id::text, i.position::text FROM audio_playlist_items i "
                            "JOIN nodes n ON n.id = i.node_id AND n.deleted_at IS NULL "
                            "AND NOT n.is_dir "
                            "WHERE i.playlist_id = $1::uuid ORDER BY i.position LIMIT 1",
                            {playlist});
                        if (!wrap.rows.empty()) {
                            next = *wrap.rows[0].cells[0];
                            next_pos = std::stoll(*wrap.rows[0].cells[1]);
                        }
                    }
                    const auto res =
                        next.empty()
                            ? co_await tx.query("UPDATE audio_player SET node_id = NULL, "
                                                "position_ms = 0, playing = FALSE, "
                                                "version = version + 1, updated_at = now(), "
                                                "updated_by = NULL WHERE space_id = $1::uuid "
                                                "AND version = $2::bigint",
                                                {sid, std::to_string(version)})
                            : co_await tx.query(
                                  "UPDATE audio_player SET node_id = $2::uuid, "
                                  "playlist_pos = $3, position_ms = 0, "
                                  "playing = TRUE, version = version + 1, "
                                  "updated_at = now(), updated_by = NULL "
                                  "WHERE space_id = $1::uuid AND version = $4::bigint",
                                  {sid, next, std::to_string(next_pos), std::to_string(version)});
                    if (res.affected == 0) {
                        co_return; // raced an editor; their state stands
                    }
                } else {
                    const auto next_rows = co_await tx.query(
                        "SELECT n.id::text FROM nodes n WHERE n.space_id = $1::uuid "
                        "AND n.deleted_at IS NULL AND NOT n.is_dir "
                        "AND (n.name, n.id) > ((SELECT name FROM nodes WHERE id = $2::uuid), "
                        "$2::uuid) "
                        "AND lower(n.name) ~ $3::text ORDER BY n.name, n.id LIMIT 1",
                        {sid, node, audio_ext_regex()});
                    const bool has_next = !next_rows.rows.empty();
                    const std::optional<std::string> next =
                        has_next ? std::optional{*next_rows.rows[0].cells[0]} : std::nullopt;
                    const auto res =
                        has_next
                            ? co_await tx.query(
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

// ---- audio playlists ---------------------------------------------------------------

namespace {

// (id::text, name) loader shared by the mutating entry points.
net::awaitable<db::row> load_playlist(db::pool& pool, std::string_view sid, std::string_view plid) {
    require_uuid(plid);
    const auto rows = co_await pool.query(
        "SELECT id::text, name FROM audio_playlists WHERE id = $1::uuid AND space_id = $2::uuid",
        {std::string{plid}, std::string{sid}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Playlist not found"};
    }
    co_return rows.rows[0];
}

// Playlist edits ping the space's channel so open tabs refetch their lists.
net::awaitable<void> notify_playlists(db::session& tx, const std::string& sid) {
    co_await tx.query("SELECT pg_notify('ether_journal', $1)", {"playlists:" + sid + ":{}"});
}

net::awaitable<audio_playlist> playlist_row(db::pool& pool, std::string_view plid) {
    const auto rows = co_await pool.query(
        "SELECT p.id::text, p.name, "
        "(SELECT count(*) FROM audio_playlist_items i JOIN nodes n ON n.id = i.node_id "
        " AND n.deleted_at IS NULL WHERE i.playlist_id = p.id)::text, "
        "(EXTRACT(EPOCH FROM p.updated_at) * 1000)::bigint::text "
        "FROM audio_playlists p WHERE p.id = $1::uuid",
        {std::string{plid}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Playlist not found"};
    }
    co_return audio_playlist{.id = *rows.rows[0].cells[0],
                             .name = *rows.rows[0].cells[1],
                             .track_count = std::stoll(rows.rows[0].cells[2].value_or("0")),
                             .updated_at = rows.rows[0].cells[3].value_or("")};
}

} // namespace

net::awaitable<std::vector<audio_playlist>>
audio_playlists_list(db::pool& pool, const auth::user& actor, std::string_view sid) {
    co_await require_audio_space(pool, actor, sid, access_role::viewer);
    const auto rows = co_await pool.query(
        "SELECT p.id::text, p.name, "
        "(SELECT count(*) FROM audio_playlist_items i JOIN nodes n ON n.id = i.node_id "
        " AND n.deleted_at IS NULL WHERE i.playlist_id = p.id)::text, "
        "(EXTRACT(EPOCH FROM p.updated_at) * 1000)::bigint::text "
        "FROM audio_playlists p WHERE p.space_id = $1::uuid ORDER BY p.name, p.id",
        {std::string{sid}});
    std::vector<audio_playlist> out;
    out.reserve(rows.rows.size());
    for (const auto& row : rows.rows) {
        out.push_back(audio_playlist{.id = *row.cells[0],
                                     .name = *row.cells[1],
                                     .track_count = std::stoll(row.cells[2].value_or("0")),
                                     .updated_at = row.cells[3].value_or("")});
    }
    co_return out;
}

net::awaitable<audio_playlist> audio_playlist_create(db::pool& pool, const auth::user& actor,
                                                     std::string_view sid, std::string_view name) {
    co_await require_audio_space(pool, actor, sid, access_role::editor);
    const std::string trimmed = clip_name(name);
    if (trimmed.empty()) {
        throw http::http_error{http::status::bad_request, "Invalid name"};
    }
    const auto created =
        co_await pool.query("INSERT INTO audio_playlists (space_id, name, created_by, updated_by) "
                            "VALUES ($1::uuid, $2, $3::uuid, $3::uuid) RETURNING id::text",
                            {std::string{sid}, trimmed, actor.id});
    co_return co_await playlist_row(pool, *created.rows[0].cells[0]);
}

// The playlist item read is the track listing joined in playlist order; the
// same live-walk keeps trashed folders' tracks out of the queue.
static constexpr const char* kPlaylistItemsSelect =
    R"(WITH RECURSIVE live AS (
         SELECT id FROM nodes
           WHERE space_id = $1::uuid AND deleted_at IS NULL AND parent_id IS NULL
         UNION ALL
         SELECT n.id FROM nodes n JOIN live l ON n.parent_id = l.id
           WHERE n.deleted_at IS NULL
       )
       SELECT n.id::text, n.name, COALESCE(v.size, 0)::text, COALESCE(am.duration_ms, 0)::text,
              am.title, am.artist, am.album, am.album_artist, am.genre, am.codec,
              COALESCE(am.track_no, 0)::text, COALESCE(am.disc_no, 0)::text,
              COALESCE(am.year, 0)::text, COALESCE(am.bitrate_kbps, 0)::text,
              COALESCE(am.sample_rate_hz, 0)::text, COALESCE(am.channels, 0)::text,
              (am.cover_hash IS NOT NULL)::int::text, i.position::text
       FROM audio_playlist_items i
       JOIN live ON live.id = i.node_id
       JOIN nodes n ON n.id = i.node_id
       LEFT JOIN versions v ON v.id = n.current_version_id
       LEFT JOIN audio_meta am ON am.node_id = n.id
       WHERE i.playlist_id = $2::uuid
       ORDER BY i.position)";

static audio_playlist_entry playlist_item_row(const db::row& row) {
    return audio_playlist_entry{
        .track =
            audio_track{.id = *row.cells[0],
                        .name = *row.cells[1],
                        .size = row.cells[2].has_value() ? std::stoll(*row.cells[2]) : 0,
                        .duration_ms = row.cells[3].has_value() ? std::stoll(*row.cells[3]) : 0,
                        .title = row.cells[4].value_or(""),
                        .artist = row.cells[5].value_or(""),
                        .album = row.cells[6].value_or(""),
                        .album_artist = row.cells[7].value_or(""),
                        .genre = row.cells[8].value_or(""),
                        .codec = row.cells[9].value_or(""),
                        .track_no = meta_int(row, 10),
                        .disc_no = meta_int(row, 11),
                        .year = meta_int(row, 12),
                        .bitrate_kbps = meta_int(row, 13),
                        .sample_rate_hz = meta_int(row, 14),
                        .channels = meta_int(row, 15),
                        .has_cover = row.cells[16].value_or("0") == "1"},
        .position = row.cells[17].has_value() ? std::stoll(*row.cells[17]) : 0};
}

net::awaitable<audio_playlist_full> audio_playlist_get(db::pool& pool, const auth::user& actor,
                                                       std::string_view sid,
                                                       std::string_view plid) {
    co_await require_audio_space(pool, actor, sid, access_role::viewer);
    const auto head = co_await load_playlist(pool, sid, plid);
    const auto items =
        co_await pool.query(kPlaylistItemsSelect, {std::string{sid}, *head.cells[0]});
    audio_playlist_full out;
    out.id = *head.cells[0];
    out.name = *head.cells[1];
    out.tracks.reserve(items.rows.size());
    for (const auto& row : items.rows) {
        out.tracks.push_back(playlist_item_row(row));
    }
    co_return out;
}

net::awaitable<audio_playlist>
audio_playlist_put(db::pool& pool, const auth::user& actor, std::string_view sid,
                   std::string_view plid, const std::optional<std::string>& name,
                   const std::optional<std::vector<std::string>>& node_ids) {
    co_await require_audio_space(pool, actor, sid, access_role::editor);
    const auto head = co_await load_playlist(pool, sid, plid);
    std::optional<std::string> new_name;
    if (name.has_value()) {
        const std::string trimmed = clip_name(*name);
        if (trimmed.empty()) {
            throw http::http_error{http::status::bad_request, "Invalid name"};
        }
        new_name = trimmed;
    }
    std::vector<std::string> ids;
    if (node_ids.has_value()) {
        if (node_ids->size() > kMaxPlaylistItems) {
            throw http::http_error{http::status::bad_request, "Playlist too long",
                                   "at most 1000 tracks per playlist"};
        }
        std::set<std::string> unique;
        for (const auto& id : *node_ids) {
            require_uuid(id);
            if (!unique.insert(id).second) {
                throw http::http_error{http::status::bad_request, "Duplicate track",
                                       "a track may appear at most once per playlist"};
            }
            ids.push_back(id);
        }
        if (!ids.empty()) {
            // One array literal beats N parameters: the uuid[] rides as text.
            std::string array_lit = "{";
            for (std::size_t i = 0; i < ids.size(); ++i) {
                if (i > 0) {
                    array_lit += ",";
                }
                array_lit += "\"" + ids[i] + "\"";
            }
            array_lit += "}";
            const auto valid = co_await pool.query(
                "SELECT count(*)::text FROM nodes n WHERE n.space_id = $1::uuid "
                "AND n.deleted_at IS NULL AND NOT n.is_dir AND n.id = ANY($2::uuid[]) "
                "AND lower(n.name) ~ $3::text",
                {std::string{sid}, array_lit, audio_ext_regex()});
            if (std::stoll(valid.rows[0].cells[0].value_or("0")) !=
                static_cast<std::int64_t>(ids.size())) {
                throw http::http_error{http::status::bad_request, "Invalid track",
                                       "a track left the space or is not audio"};
            }
        }
    }
    const std::string plid_str = *head.cells[0];
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        if (node_ids.has_value()) {
            co_await tx.query("DELETE FROM audio_playlist_items WHERE playlist_id = $1::uuid",
                              {plid_str});
            for (std::size_t i = 0; i < ids.size(); ++i) {
                co_await tx.query(
                    "INSERT INTO audio_playlist_items (playlist_id, position, node_id, added_by) "
                    "VALUES ($1::uuid, $2, $3::uuid, $4::uuid)",
                    {plid_str, std::to_string(i), ids[i], actor.id});
            }
        }
        if (new_name.has_value() || node_ids.has_value()) {
            co_await tx.query(
                "UPDATE audio_playlists SET name = COALESCE($2, name), updated_by = $3::uuid, "
                "updated_at = now() WHERE id = $1::uuid",
                {plid_str, new_name, actor.id});
            co_await notify_playlists(tx, std::string{sid});
        }
        co_return;
    });
    co_return co_await playlist_row(pool, plid_str);
}

net::awaitable<void> audio_playlist_delete(db::pool& pool, const auth::user& actor,
                                           std::string_view sid, std::string_view plid) {
    co_await require_audio_space(pool, actor, sid, access_role::editor);
    const auto head = co_await load_playlist(pool, sid, plid);
    const std::string plid_str = *head.cells[0];
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        // audio_player.playlist_id detaches via ON DELETE SET NULL: the room
        // keeps playing its current track and falls back to name order.
        co_await tx.query("DELETE FROM audio_playlists WHERE id = $1::uuid", {plid_str});
        co_await notify_playlists(tx, std::string{sid});
        co_return;
    });
}

// ---- musicbrainz -----------------------------------------------------------------------

namespace {

constexpr std::size_t kMbTextLimit = 300;

std::string mb_clip(std::string_view text, std::size_t limit) {
    return std::string{text.substr(0, limit)};
}

// MB's API wants percent-encoded queries; boost::urls could do it, but a
// small encoder keeps the dependency surface here flat.
std::string mb_url_encode(std::string_view text) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        const auto byte = static_cast<unsigned char>(c);
        const bool safe = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                          (c >= 'a' && c <= 'z') || c == '-' || c == '_' || c == '.' || c == '~' ||
                          c == '+';
        if (safe) {
            out.push_back(c);
        } else {
            out.push_back('%');
            out.push_back(kHex[byte >> 4]);
            out.push_back(kHex[byte & 0xF]);
        }
    }
    return out;
}

// Their UA policy wants an identity with contact info; admins set the
// contact per instance (mb_contact), the version comes from CMake.
std::string mb_user_agent(const instance_settings& settings) {
    std::string ua = std::string{"etherd/"} + core::version();
    if (!settings.mb_contact.empty()) {
        ua += " (" + mb_clip(settings.mb_contact, kMbTextLimit) + ")";
    }
    return ua;
}

// One lookup through either the real fetch (UA from settings, bad-gateway on
// trouble) or the injected test fetcher. Non-200s throw — a cover's 404 is
// the same surface as any other lookup miss.
net::awaitable<mb_fetch_result> mb_call(db::pool& pool, const std::string& url,
                                        const musicbrainz_fetcher& fetch) {
    if (fetch) {
        const auto res = co_await fetch(url);
        if (!res.has_value() || res->status != 200) {
            throw http::http_error{http::status::bad_gateway, "MusicBrainz lookup failed",
                                   "the lookup did not answer 200"};
        }
        co_return *res;
    }
    const auto settings = co_await read_settings(pool);
    std::string why = "MusicBrainz did not answer";
    const auto doc = co_await fetch_mb(url, mb_user_agent(settings), why);
    if (!doc.has_value() || doc->status != 200) {
        throw http::http_error{http::status::bad_gateway, "MusicBrainz lookup failed", why};
    }
    co_return mb_fetch_result{
        .status = doc->status, .mime = std::move(doc->mime), .body = std::move(doc->body)};
}

// artist-credit is a list of {name, joinphrase} parts; join it like the site
// prints it.
std::string mb_artist_credit(const json::object& entry) {
    const auto* credit = entry.if_contains("artist-credit");
    if (credit == nullptr || !credit->is_array()) {
        return "";
    }
    std::string out;
    for (const auto& part : credit->as_array()) {
        if (part.is_string()) {
            out += std::string{part.as_string()};
            continue;
        }
        if (!part.is_object()) {
            continue;
        }
        const auto& piece = part.as_object();
        if (const auto* name = piece.if_contains("name"); name != nullptr && name->is_string()) {
            out += std::string{name->as_string()};
        }
        if (const auto* join = piece.if_contains("joinphrase");
            join != nullptr && join->is_string()) {
            out += std::string{join->as_string()};
        }
    }
    return mb_clip(out, kMbTextLimit);
}

// Genre tags ride as a voted list keyed `name` (older dumps may say `title`);
// the loudest vote wins. Clipped to the committed-tag limit so an applied
// genre never carries more text than a commit-time tag could.
std::string mb_top_genre(const json::object& entry) {
    const auto* genres = entry.if_contains("genres");
    if (genres == nullptr || !genres->is_array()) {
        return "";
    }
    std::string top;
    long long best = -1;
    for (const auto& genre : genres->as_array()) {
        if (!genre.is_object()) {
            continue;
        }
        const auto& g = genre.as_object();
        const auto str = [&g](const char* field) -> std::string {
            const auto* value = g.if_contains(field);
            return value != nullptr && value->is_string() ? std::string{value->as_string()}
                                                          : std::string{};
        };
        long long count = 0;
        if (const auto* votes = g.if_contains("count"); votes != nullptr && votes->is_int64()) {
            count = votes->as_int64();
        }
        std::string name = str("name");
        if (name.empty()) {
            name = str("title");
        }
        if (!name.empty() && count > best) {
            best = count;
            top = std::move(name);
        }
    }
    return top.empty() ? std::string{} : mb_clip(top, 100);
}

// The web only renders a few fields per result; pass through those so
// responses stay small and stable.
std::string trim_mb_search(std::string_view body, std::string_view entity) {
    json::value parsed;
    try {
        parsed = json::parse(body);
    } catch (const std::exception&) {
        return R"({"error":"MusicBrainz sent something we could not read"})";
    }
    if (!parsed.is_object()) {
        return R"({"error":"MusicBrainz sent something we could not read"})";
    }
    const auto& obj = parsed.as_object();
    const char* key = entity == "recording" ? "recordings" : "releases";
    json::array out;
    if (const auto* entries = obj.if_contains(key); entries != nullptr && entries->is_array()) {
        for (const auto& entry : entries->as_array()) {
            if (!entry.is_object() || out.size() >= 25) {
                continue;
            }
            const auto& e = entry.as_object();
            const auto str = [&e](const char* field) -> std::string {
                const auto* value = e.if_contains(field);
                return value != nullptr && value->is_string() ? std::string{value->as_string()}
                                                              : std::string{};
            };
            json::object item{{"id", str("id")},
                              {"title", str("title")},
                              {"artist", mb_artist_credit(e)},
                              {"date", str(entity == "recording" ? "first-release-date" : "date")},
                              {"genre", mb_top_genre(e)}};
            if (entity == "recording") {
                const auto* length = e.if_contains("length");
                item["duration_ms"] = length != nullptr && length->is_int64()
                                          ? json::value{length->as_int64()}
                                          : json::value{0};
                json::array releases;
                if (const auto* list = e.if_contains("releases");
                    list != nullptr && list->is_array()) {
                    for (const auto& release : list->as_array()) {
                        if (!release.is_object() || releases.size() >= 5) {
                            break;
                        }
                        const auto& r = release.as_object();
                        const auto rstr = [&r](const char* field) -> std::string {
                            const auto* value = r.if_contains(field);
                            return value != nullptr && value->is_string()
                                       ? std::string{value->as_string()}
                                       : std::string{};
                        };
                        releases.push_back(json::object{
                            {"id", rstr("id")}, {"title", rstr("title")}, {"date", rstr("date")}});
                    }
                }
                item["releases"] = std::move(releases);
            } else {
                const auto* caa = e.if_contains("cover-art-archive");
                item["has_cover"] = caa != nullptr && caa->is_object() &&
                                    caa->as_object().if_contains("front") != nullptr &&
                                    caa->as_object().at("front").is_bool() &&
                                    caa->as_object().at("front").as_bool();
            }
            out.push_back(std::move(item));
        }
    }
    return json::serialize(json::object{{key, std::move(out)}});
}

// A release's track list, normalized for the album-match flow: one lookup
// feeds every file in a folder instead of one search per track.
std::string trim_mb_release_impl(std::string_view body);

// Catch-all: a shape we didn't anticipate must surface as a message in the
// modal, never as a 500 on a route the user just clicked.
std::string trim_mb_release(std::string_view body) {
    try {
        return trim_mb_release_impl(body);
    } catch (const std::exception& err) {
        spdlog::warn("release trim failed: {}", err.what());
        return R"({"error":"MusicBrainz sent a release we could not read"})";
    }
}

std::string trim_mb_release_impl(std::string_view body) {
    json::value parsed;
    try {
        parsed = json::parse(body);
    } catch (const std::exception&) {
        return R"({"error":"MusicBrainz sent something we could not read"})";
    }
    if (!parsed.is_object()) {
        return R"({"error":"MusicBrainz sent something we could not read"})";
    }
    const auto& obj = parsed.as_object();
    const auto artist = mb_artist_credit(obj);
    const auto str = [&obj](const char* field) -> std::string {
        const auto* value = obj.if_contains(field);
        return value != nullptr && value->is_string() ? std::string{value->as_string()}
                                                      : std::string{};
    };
    const std::string date = str("date");
    json::array tracks;
    if (const auto* media = obj.if_contains("media"); media != nullptr && media->is_array()) {
        for (const auto& medium : media->as_array()) {
            if (!medium.is_object()) {
                continue;
            }
            const auto* list = medium.as_object().if_contains("tracks");
            if (list == nullptr || !list->is_array()) {
                continue;
            }
            for (const auto& entry : list->as_array()) {
                if (!entry.is_object() || tracks.size() >= 200) {
                    continue;
                }
                const auto& t = entry.as_object();
                const auto tstr = [&t](const char* field) -> std::string {
                    const auto* value = t.if_contains(field);
                    return value != nullptr && value->is_string() ? std::string{value->as_string()}
                                                                  : std::string{};
                };
                const auto* length = t.if_contains("length");
                // A track without its own credit belongs to the release artist.
                const auto* credit = t.if_contains("artist-credit");
                const auto track_artist =
                    credit != nullptr && credit->is_array() && !credit->as_array().empty()
                        ? mb_artist_credit(t)
                        : artist;
                // Genres hang off the embedded recording; fall back to the
                // track body for flattened shapes.
                const auto* recording = t.if_contains("recording");
                const std::string track_genre = recording != nullptr && recording->is_object()
                                                    ? mb_top_genre(recording->as_object())
                                                    : std::string{};
                tracks.push_back(json::object{
                    {"position", t.if_contains("position") != nullptr && t.at("position").is_int64()
                                     ? json::value{t.at("position").as_int64()}
                                     : json::value{0}},
                    {"title", mb_clip(tstr("title"), kMbTextLimit)},
                    {"artist", mb_clip(track_artist, kMbTextLimit)},
                    {"length_ms", length != nullptr && length->is_int64()
                                      ? json::value{length->as_int64()}
                                      : json::value{0}},
                    {"genre", !track_genre.empty() ? json::value{track_genre}
                                                   : json::value{mb_top_genre(t)}},
                });
            }
        }
    }
    const bool year_ok =
        date.size() >= 4 &&
        std::all_of(date.begin(), date.begin() + 4, [](char ch) { return ch >= '0' && ch <= '9'; });
    return json::serialize(
        json::object{{"title", mb_clip(str("title"), kMbTextLimit)},
                     {"artist", mb_clip(artist, kMbTextLimit)},
                     {"date", date},
                     {"year", year_ok ? json::value{std::stoi(date.substr(0, 4))} : json::value{0}},
                     // Release-level genre (release-group votes): the seed for
                     // the album-match flow; tracks may carry their own.
                     {"genre", mb_top_genre(obj)},
                     {"tracks", std::move(tracks)}});
}

} // namespace

net::awaitable<std::string> musicbrainz_search(db::pool& pool, const auth::user& actor,
                                               std::string_view sid, std::string_view query,
                                               std::string_view entity,
                                               const musicbrainz_fetcher& fetch) {
    co_await require_audio_space(pool, actor, sid, access_role::viewer);
    if (entity != "recording" && entity != "release") {
        throw http::http_error{http::status::bad_request, "Invalid entity",
                               "entity must be recording or release"};
    }
    if (query.empty() || query.size() > 300) {
        throw http::http_error{http::status::bad_request, "Invalid query"};
    }
    const std::string url = "https://musicbrainz.org/ws/2/" + std::string{entity} +
                            "/?query=" + mb_url_encode(query) + "&fmt=json&limit=25";
    const auto doc = co_await mb_call(pool, url, fetch);
    co_return trim_mb_search(doc.body, entity);
}

net::awaitable<std::string> musicbrainz_release(db::pool& pool, const auth::user& actor,
                                                std::string_view sid, std::string_view release_id,
                                                const musicbrainz_fetcher& fetch) {
    co_await require_audio_space(pool, actor, sid, access_role::viewer);
    // The id rides in the request URL: only a uuid shape gets through.
    require_uuid(release_id);
    const std::string url = "https://musicbrainz.org/ws/2/release/" + std::string{release_id} +
                            "?inc=recordings+artist-credits+genres&fmt=json";
    const auto doc = co_await mb_call(pool, url, fetch);
    co_return trim_mb_release(doc.body);
}

net::awaitable<void> musicbrainz_apply(db::pool& pool, const auth::user& actor,
                                       std::string_view nid, const musicbrainz_fields& fields,
                                       std::string_view release_id, std::int64_t duration_ms,
                                       bool cover, const musicbrainz_fetcher& fetch) {
    require_uuid(nid);
    const node_info node = co_await fetch_node(pool, nid);
    if ((co_await role_on_node(pool, actor, node)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "editors apply lookups"};
    }
    const auto kind = co_await pool.query(
        "SELECT kind FROM spaces WHERE id = $1::uuid AND deleted_at IS NULL", {node.space_id});
    if (kind.rows.empty() || kind.rows[0].cells[0].value_or("") != "audio") {
        throw http::http_error{http::status::bad_request, "Not an audio space"};
    }
    if (!audio_extension(node.name)) {
        throw http::http_error{http::status::bad_request, "Not an audio file"};
    }
    if (duration_ms < 0 || duration_ms > 43200000) {
        throw http::http_error{http::status::bad_request, "Invalid duration"};
    }
    // The cover fetch runs outside the transaction — a network call has no
    // place inside one. CAA answers 307s onto the archive; the SSRF guard
    // re-checks every hop of that chain.
    std::optional<std::string> cover_bytes;
    std::string cover_mime;
    if (cover) {
        if (release_id.empty()) {
            throw http::http_error{http::status::bad_request, "Missing release",
                                   "cover art needs the release id"};
        }
        require_uuid(release_id);
        // A batch apply covers every track of one release: fetch CAA once,
        // then reuse the cached bytes for the rest of the run.
        static std::mutex cover_gate;
        static std::map<std::pair<std::string, std::string>, std::pair<std::string, std::string>>
            cover_cache; // (space, release) -> (bytes, mime); entries capped below
        const std::pair<std::string, std::string> cache_key{std::string{node.space_id},
                                                            std::string{release_id}};
        {
            const std::lock_guard lock{cover_gate};
            if (const auto hit = cover_cache.find(cache_key); hit != cover_cache.end()) {
                cover_bytes = hit->second.first;
                cover_mime = hit->second.second;
            }
        }
        if (!cover_bytes.has_value()) {
            const std::string url =
                "https://coverartarchive.org/release/" + std::string{release_id} + "/front-500";
            const auto doc = co_await mb_call(pool, url, fetch);
            if (!doc.mime.starts_with("image/")) {
                throw http::http_error{http::status::bad_gateway, "Cover art fetch failed",
                                       "the archive did not send an image"};
            }
            cover_bytes = std::move(doc.body);
            cover_mime = doc.mime;
            const std::lock_guard lock{cover_gate};
            if (cover_cache.size() >= 32) {
                cover_cache.clear();
            }
            cover_cache.emplace(cache_key, std::pair{*cover_bytes, cover_mime});
        }
    }
    // Empty fields mean "keep what the track has" on conflict; the INSERT arm
    // seeds the row for untagged files with the client's measured duration
    // (0 = placeholder the browser still fills in).
    const auto opt_text = [](const std::string& text) -> std::optional<std::string> {
        return text.empty() ? std::nullopt : std::optional{mb_clip(text, kMbTextLimit)};
    };
    const auto opt_int = [](int value) -> std::optional<std::string> {
        return value > 0 ? std::optional{std::to_string(value)} : std::nullopt;
    };
    const auto bytes_of = [](const std::string& text) {
        return std::span<const std::byte>(reinterpret_cast<const std::byte*>(text.data()),
                                          text.size());
    };
    std::optional<std::string> cover_hash;
    if (cover_bytes.has_value()) {
        cover_hash = store::to_hex(store::hash_bytes(bytes_of(*cover_bytes)));
    }
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        if (cover_hash.has_value()) {
            co_await tx.query(
                "INSERT INTO audio_covers (space_id, hash, data, mime) "
                "VALUES ($1::uuid, decode($2, 'hex'), decode($3, 'hex'), $4::text) "
                "ON CONFLICT (space_id, hash) DO UPDATE SET data = EXCLUDED.data, "
                "mime = EXCLUDED.mime",
                {node.space_id, *cover_hash, store::to_hex(bytes_of(*cover_bytes)), cover_mime});
        }
        co_await tx.query(
            "INSERT INTO audio_meta (node_id, space_id, duration_ms, measured_by, title, artist, "
            "album, album_artist, track_no, year, genre, cover_hash, cover_mime) "
            "VALUES ($1::uuid, $2::uuid, $3, NULL, $4::text, $5::text, $6::text, $7::text, "
            "$8::int, $9::int, $10::text, decode($11::text, 'hex'), $12::text) "
            "ON CONFLICT (node_id) DO UPDATE SET "
            "title = COALESCE($4::text, audio_meta.title), "
            "artist = COALESCE($5::text, audio_meta.artist), "
            "album = COALESCE($6::text, audio_meta.album), "
            "album_artist = COALESCE($7::text, audio_meta.album_artist), "
            "track_no = COALESCE($8::int, audio_meta.track_no), "
            "year = COALESCE($9::int, audio_meta.year), "
            "genre = COALESCE($10::text, audio_meta.genre), "
            "cover_hash = COALESCE(decode($11::text, 'hex'), audio_meta.cover_hash), "
            "cover_mime = COALESCE($12::text, audio_meta.cover_mime), updated_at = now()",
            // Unknown duration stores 0 (= "not measured yet"): the advance
            // pass skips such rows, and the first web playback measures the
            // real value — never a fake 1 ms length that ends tracks early.
            {node.id, node.space_id, std::to_string(duration_ms > 0 ? duration_ms : 0),
             opt_text(fields.title), opt_text(fields.artist), opt_text(fields.album),
             opt_text(fields.album_artist), opt_int(fields.track_no), opt_int(fields.year),
             opt_text(fields.genre), cover_hash,
             cover_bytes.has_value() ? std::optional{cover_mime} : std::nullopt});
    });
}

} // namespace ether::sync
