// Per-user backup routes: streamed archive download, manifest-based restore.

#include "routes_detail.hpp"

#include <ether/auth/http.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>
#include <ether/sync/backup.hpp>

namespace ether::sync {

void wire_backup_routes(http::router& routes, db::pool& pool, store::store& storage) {
    routes.add(
        http::verb::get, "/api/v1/me/backup",
        [&pool, &storage](const request& req, const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            co_return co_await backup::make_archive(pool, storage, actor);
        });

    routes.add(
        http::verb::post, "/api/v1/me/backup/restore",
        [&pool, &storage](const request& req, const params&) -> http::net::awaitable<response> {
            const auto actor = co_await auth::require_user(pool, req);
            const auto body = http::require_object(req);
            co_return http::make_json(http::status::created,
                                      co_await backup::restore(pool, storage, actor, body));
        });
}

} // namespace ether::sync
