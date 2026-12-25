#include "routes_detail.hpp"

#include <boost/url.hpp>

#include <ether/auth/http.hpp>

namespace ether::sync {

// Composes the domain route sets; each routes_*.cpp wires one area.
void wire_sync_routes(http::router& routes, db::pool& pool, store::store& storage,
                      fed::instance* fed) {
    // The proxy gate runs before the routes: it short-circuits only for
    // spaces whose origin is a federation peer.
    routes.use(federation_proxy_gate(&pool, fed));
    wire_files_routes(routes, pool, storage);
    wire_collab_routes(routes, pool, storage);
    wire_board_routes(routes, pool);
    wire_notes_routes(routes, pool);
    wire_feeds_routes(routes, pool);
    wire_audio_routes(routes, pool);
    wire_calendar_routes(routes, pool);
    wire_recipes_routes(routes, pool, storage);
    wire_contacts_routes(routes, pool);
    wire_chat_routes(routes, pool, fed);
    wire_social_routes(routes, pool, fed);
    wire_vault_routes(routes, pool, storage);
    wire_admin_routes(routes, pool, storage);
    wire_backup_routes(routes, pool, storage);
}

http::ws_config make_ws_config(
    db::pool& pool,
    std::function<std::optional<std::string>(const std::string& ticket)> consume_ticket) {
    http::ws_config config;
    config.path = "/api/v1/events";
    config.authorize =
        [&pool, consume_ticket](
            const request& req) -> http::net::awaitable<std::optional<std::vector<std::string>>> {
        std::string user_id;
        // Tickets win: one-time, so a leaked URL carries nothing usable.
        if (const auto parsed = boost::urls::parse_origin_form(req.target());
            parsed.has_value() && consume_ticket != nullptr) {
            for (const auto& param : parsed->params()) {
                if (param.key == "ticket" && !param.value.empty()) {
                    if (auto id =
                            consume_ticket(std::string{param.value.begin(), param.value.end()});
                        id.has_value()) {
                        user_id = *id;
                    }
                    break;
                }
            }
        }
        if (user_id.empty()) {
            const auto token = auth::query_token(req);
            if (!token.has_value()) {
                co_return std::nullopt;
            }
            const auto user = co_await auth::resolve_session(pool, *token);
            if (!user.has_value()) {
                co_return std::nullopt;
            }
            user_id = user->id;
        }
        const auto parsed = boost::urls::parse_origin_form(req.target());
        if (!parsed.has_value()) {
            co_return std::nullopt;
        }
        std::string space_id;
        for (const auto& param : parsed->params()) {
            if (param.key == "space") {
                space_id = std::string{param.value.begin(), param.value.end()};
            }
        }
        if (space_id.empty()) {
            // No space requested: the socket rides the personal channel only
            // (chat and notification pings).
            co_return std::vector<std::string>{"user:" + user_id};
        }
        auto allowed = co_await pool.query(
            "SELECT 1 FROM spaces s WHERE s.id = $1::uuid AND s.deleted_at IS NULL AND ("
            "  s.owner_id = $2::uuid OR EXISTS ("
            "    SELECT 1 FROM grants g WHERE"
            "      ((g.node_id IS NULL AND g.space_id = s.id)"
            "       OR (g.node_id IS NOT NULL AND g.node_id IN"
            "           (SELECT n.id FROM nodes n WHERE n.space_id = s.id)))"
            "      AND ((g.principal_type = 'user' AND g.principal_id = $2::uuid)"
            "        OR (g.principal_type = 'group' AND g.principal_id IN"
            "            (SELECT group_id FROM group_members WHERE user_id = $2::uuid)))))",
            {space_id, user_id});
        if (allowed.rows.empty()) {
            co_return std::nullopt;
        }
        // Every socket also rides its personal channel: chat and notification
        // pings reach it regardless of which space view opened the socket.
        co_return std::vector<std::string>{"user:" + user_id, space_id};
    };
    return config;
}

} // namespace ether::sync
