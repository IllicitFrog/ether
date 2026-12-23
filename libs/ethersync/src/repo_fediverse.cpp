// Fediverse citizen domain: one ActivityPub actor per user, admin-approved.
// Request creates the row with a fresh RSA keypair; approval flips state and
// is what makes the handle resolvable (WebFinger answers approved actors only).
// Nothing here talks HTTP — transport lives in the scraper family and the
// delivery loop; this file is pure state.
#include "ether/sync/httpsig.hpp"
#include "ether/sync/repo.hpp"
#include "repo_shared.hpp"

#include <ether/http/problem.hpp>

#include <boost/json.hpp>

#include <string>
#include <string_view>

namespace ether::sync {

namespace auth = ether::auth;
namespace db = ether::db;
namespace http = ether::http;
namespace json = boost::json;

namespace {

constexpr const char* kActorColumns =
    "a.id::text, a.user_id::text, COALESCE(u.username, ''), a.handle, a.state, a.note, "
    "a.requested_at::text";

fediverse_actor parse_actor_row(const db::row& row) {
    return fediverse_actor{.id = *row.cells[0],
                           .user_id = *row.cells[1],
                           .username = row.cells[2].value_or(""),
                           .handle = *row.cells[3],
                           .state = *row.cells[4],
                           .note = row.cells[5].value_or(""),
                           .requested_at = *row.cells[6]};
}

} // namespace

net::awaitable<fediverse_actor> request_fediverse_actor(db::pool& pool, const auth::user& actor,
                                                        std::string_view domain) {
    if (domain.empty()) {
        throw http::http_error{http::status::forbidden, "Fediverse is not enabled on this server"};
    }
    const auto existing = co_await fediverse_identity(pool, actor);
    if (existing.has_value()) {
        throw http::http_error{http::status::conflict, "Identity already requested"};
    }
    // Handle derives from the account name: usernames are validated
    // ([A-Za-z0-9._-]) at signup, so the handle is URL-safe as-is.
    const std::string handle = actor.username + "@" + std::string{domain};
    auto keys = httpsig::generate_actor_keypair();
    try {
        auto rows = co_await pool.query(
            std::string{
                "INSERT INTO fediverse_actors (user_id, handle, public_key_pem, private_key_pem) "
                "VALUES ($1::uuid, $2, $3, $4) RETURNING "} +
                kActorColumns,
            {actor.id, handle, keys.public_pem, keys.private_pem});
        co_return parse_actor_row(rows.rows[0]);
    } catch (const db::error& err) {
        if (err.sqlstate() == "23505") {
            // Handle collision across domains can only happen when the domain
            // changed under an existing username — say so plainly.
            throw http::http_error{http::status::conflict, "Handle already taken"};
        }
        throw;
    }
}

net::awaitable<std::optional<fediverse_actor>> fediverse_identity(db::pool& pool,
                                                                  const auth::user& actor) {
    auto rows =
        co_await pool.query(std::string{"SELECT "} + kActorColumns +
                                " FROM fediverse_actors a "
                                "LEFT JOIN users u ON u.id = a.user_id WHERE a.user_id = $1::uuid",
                            {actor.id});
    if (rows.rows.empty()) {
        co_return std::nullopt;
    }
    co_return parse_actor_row(rows.rows[0]);
}

net::awaitable<std::vector<fediverse_actor>> list_fediverse_actors(db::pool& pool,
                                                                   std::string_view state) {
    if (state != "pending" && state != "approved" && state != "rejected") {
        throw http::http_error{http::status::bad_request,
                               "state must be pending, approved or rejected"};
    }
    auto rows = co_await pool.query(std::string{"SELECT "} + kActorColumns +
                                        " FROM fediverse_actors a "
                                        "LEFT JOIN users u ON u.id = a.user_id WHERE a.state = $1 "
                                        "ORDER BY a.requested_at",
                                    {std::string{state}});
    std::vector<fediverse_actor> out;
    out.reserve(rows.rows.size());
    for (const auto& row : rows.rows) {
        out.push_back(parse_actor_row(row));
    }
    co_return out;
}

net::awaitable<fediverse_actor> decide_fediverse_actor(db::pool& pool, std::string_view actor_id,
                                                       bool approve, std::string_view note) {
    if (note.size() > 500) {
        throw http::http_error{http::status::bad_request, "note must be at most 500 characters"};
    }
    auto rows = co_await pool.query(
        std::string{"UPDATE fediverse_actors SET state = $2, note = $3, decided_at = now() "
                    "WHERE id = $1::uuid AND state = 'pending' RETURNING "} +
            kActorColumns,
        {std::string{actor_id}, approve ? "approved" : "rejected", std::string{note}});
    if (rows.rows.empty()) {
        // Distinguish a decided actor from a missing one — the admin page
        // shows both, with different messages.
        auto exists = co_await pool.query("SELECT 1 FROM fediverse_actors WHERE id = $1::uuid",
                                          {std::string{actor_id}});
        if (exists.rows.empty()) {
            throw http::http_error{http::status::not_found, "Actor not found"};
        }
        throw http::http_error{http::status::conflict, "Actor already decided"};
    }
    co_return parse_actor_row(rows.rows[0]);
}

} // namespace ether::sync
