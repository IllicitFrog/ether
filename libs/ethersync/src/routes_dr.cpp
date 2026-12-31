// Disaster-recovery routes: mirror the whole server out (chunk-store
// envelopes, master key, pg_dump) and restore it back into a fresh install.
// Restore mode is the empty server itself: the gate is one seeded admin and
// zero spaces, so a server with data refuses every write side.
//
// Apply runs pg_restore against etherd's own (idle) database pool — safe
// here because idle libpq connections hold no table locks and this codebase
// keeps no named prepared statements — then swaps the staged master key and
// exits with code 42. systemd's Restart=on-failure brings the server back
// up on the restored data, and the in-memory AEAD key is reloaded by that
// boot; a restart after the swap is mandatory, not optional.

#include "routes_detail.hpp"

#include <algorithm>
#include <boost/json.hpp>
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <fstream>
#include <istream>
#include <optional>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

#include <ether/auth/http.hpp>
#include <ether/content/hash.hpp>
#include <ether/http/json.hpp>
#include <ether/http/problem.hpp>

namespace ether::sync {

// The DR flow shells out to the postgres client tools and uses fork/waitpid —
// a server-ops feature that only ships on the POSIX deployment.
#if !defined(_WIN32)

namespace {

std::function<void()> g_on_restart;

namespace json = boost::json;
namespace net = boost::asio;

// 64 lowercase hex chars: object paths are built from this, so anything else
// is a path-traversal attempt, not a hash.
bool valid_hash(const std::string& hex) {
    return hex.size() == 64 && std::all_of(hex.begin(), hex.end(), [](unsigned char c) {
               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
           });
}

// Runs a postgres client binary to completion (blocking — callers keep this
// on the file pool); stdout lands in `out_path`, diagnostics pass through to
// the journal via the inherited stderr. Returns the child's exit status.
int run_pg_tool(const std::string& bin, const std::vector<std::string>& args,
                const std::optional<std::string>& out_path) {
    int out_fd = -1;
    if (out_path.has_value()) {
        std::error_code ec;
        std::filesystem::create_directories(std::filesystem::path(*out_path).parent_path(), ec);
        out_fd = ::open(out_path->c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
        if (out_fd < 0) {
            throw std::runtime_error{"cannot open " + *out_path + " for " + bin};
        }
    }
    std::vector<char*> argv;
    argv.push_back(const_cast<char*>(bin.c_str()));
    for (const auto& arg : args) {
        argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);
    const pid_t pid = ::fork();
    if (pid < 0) {
        if (out_fd >= 0) {
            ::close(out_fd);
        }
        throw std::runtime_error{"cannot fork for " + bin};
    }
    if (pid == 0) {
        if (out_fd >= 0) {
            ::dup2(out_fd, STDOUT_FILENO);
            ::close(out_fd);
        }
        ::execvp(bin.c_str(), argv.data());
        _exit(127);
    }
    if (out_fd >= 0) {
        ::close(out_fd);
    }
    int status = 0;
    if (::waitpid(pid, &status, 0) < 0) {
        throw std::runtime_error{"waitpid failed for " + bin};
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return -1;
}

// Streams a finished file through chunked transfer; the file pool does the
// reads and removes the file when the stream drains.
class file_source final : public http::body_source {
  public:
    file_source(std::filesystem::path path, net::thread_pool& pool, bool unlink_when_done)
        : path_{std::move(path)}, pool_{pool}, unlink_{unlink_when_done} {}

    net::awaitable<std::optional<std::vector<std::byte>>> next() override {
        co_return co_await net::co_spawn(
            pool_,
            [this]() -> net::awaitable<std::optional<std::vector<std::byte>>> {
                if (done_) {
                    co_return std::nullopt;
                }
                if (!in_.is_open()) {
                    in_.open(path_, std::ios::binary);
                    if (!in_) {
                        done_ = true;
                        throw std::runtime_error{"cannot stream " + path_.string()};
                    }
                }
                std::vector<std::byte> buf(256 * 1024);
                in_.read(reinterpret_cast<char*>(buf.data()),
                         static_cast<std::streamsize>(buf.size()));
                const auto got = static_cast<std::size_t>(in_.gcount());
                if (got == 0) {
                    done_ = true;
                    in_.close();
                    if (unlink_) {
                        std::error_code ec;
                        std::filesystem::remove(path_, ec);
                    }
                    co_return std::nullopt;
                }
                buf.resize(got);
                co_return std::optional{std::move(buf)};
            },
            net::use_awaitable);
    }

  private:
    std::filesystem::path path_;
    net::thread_pool& pool_;
    bool unlink_;
    bool done_{false};
    std::ifstream in_;
};

} // namespace

void wire_dr_routes_posix(http::router& routes, db::pool& pool, store::store& storage,
                          std::function<void()> on_restart) {
    g_on_restart = on_restart;
    auto require_admin = [&pool](const request& req) -> http::net::awaitable<auth::user> {
        const auto actor = co_await auth::require_user(pool, req);
        if (actor.role != "admin") {
            throw http::http_error{http::status::forbidden, "Forbidden", "admin role required"};
        }
        co_return actor;
    };

    // Restore mode = a fresh install: the seeded admin and nothing else. One
    // user row and zero spaces means nobody has started using this server.
    auto require_restore_mode = [&pool]() -> http::net::awaitable<void> {
        const auto row = co_await pool.query(
            "SELECT (SELECT count(*) FROM users)::text, (SELECT count(*) FROM spaces)::text");
        const auto& c = row.rows[0].cells;
        if (*c[0] != "1" || *c[1] != "0") {
            throw http::http_error{http::status::conflict, "Not in restore mode",
                                   "restore endpoints only answer a fresh server"};
        }
        co_return;
    };

    // ---- backup sync: the mirror side --------------------------------------
    // The read side must NOT require restore mode: the daily sync pulls from a
    // lived-in source — admin auth gates here, restore mode guards writes only.

    routes.add(http::verb::get, "/api/v1/admin/store/manifest",
               [&pool, require_admin](const request& req,
                                      const params&) -> http::net::awaitable<response> {
                   (void)co_await require_admin(req);
                   std::optional<std::string> after;
                   if (const auto value = query_param(req, "after"); value && valid_hash(*value)) {
                       after = *value;
                   }
                   std::uint64_t limit = 2000;
                   if (const auto value = query_param(req, "limit")) {
                       if (value->empty() ||
                           !std::all_of(value->begin(), value->end(),
                                        [](unsigned char c) { return c >= '0' && c <= '9'; })) {
                           throw http::http_error{http::status::bad_request, "invalid limit"};
                       }
                       limit = std::clamp<std::uint64_t>(std::stoull(*value), 1, 5000);
                   }
                   // The chunks table is the source of truth; objects on disk mirror
                   // it (sweep_orphans removes strays). Keyset pagination on the
                   // unique hash index tolerates concurrent GC between pages.
                   std::vector<std::optional<std::string>> sql_params;
                   std::string sql = "SELECT encode(hash, 'hex') FROM chunks";
                   if (after.has_value()) {
                       sql += " WHERE hash > decode($1, 'hex')";
                       sql_params.push_back(*after);
                   }
                   sql += " ORDER BY hash LIMIT " + std::to_string(limit + 1);
                   const auto res = co_await pool.query(sql, sql_params);
                   json::array hashes;
                   std::optional<std::string> next;
                   for (const auto& r : res.rows) {
                       const std::string hex{*r.cells[0]};
                       if (hashes.size() >= limit) {
                           next = hex;
                           break;
                       }
                       hashes.emplace_back(hex);
                   }
                   co_return http::make_json(
                       http::status::ok, json::object{{"hashes", std::move(hashes)},
                                                      {"next", next.has_value() ? json::value{*next}
                                                                                : json::value{}}});
               });

    routes.add(http::verb::get, "/api/v1/admin/store/objects/{hash}",
               [&storage, require_admin](const request& req,
                                         const params& p) -> http::net::awaitable<response> {
                   (void)co_await require_admin(req);
                   if (!valid_hash(p.at("hash"))) {
                       throw http::http_error{http::status::bad_request, "invalid object hash"};
                   }
                   const auto bytes = co_await storage.raw_object(p.at("hash"));
                   response res{http::status::ok, 11};
                   res.set(http::field::content_type, "application/octet-stream");
                   res.body().assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::get, "/api/v1/admin/store/key",
               [&storage, require_admin](const request& req,
                                         const params&) -> http::net::awaitable<response> {
                   (void)co_await require_admin(req);
                   const auto key = co_await storage.raw_master_key();
                   if (!key.has_value()) {
                       throw http::http_error{http::status::not_found, "No master key",
                                              "this server's store is unencrypted"};
                   }
                   response res{http::status::ok, 11};
                   res.set(http::field::content_type, "application/octet-stream");
                   res.body().assign(reinterpret_cast<const char*>(key->data()), key->size());
                   res.prepare_payload();
                   co_return res;
               });

    // pg_dump runs to a server-side temp file before a single response byte
    // flows: a slow dump on weak hardware happens up front, and the stream
    // itself then runs at disk speed. The temp is per-request — a shared one
    // would need a lock held until the stream drains, not just until the
    // handler returns.
    routes.add(
        http::verb::post, "/api/v1/admin/backup/db",
        [&pool, &storage, require_admin](const request& req,
                                         const params&) -> http::net::awaitable<response> {
            (void)co_await require_admin(req);
            const auto temp =
                storage.root() / "restore" /
                ("sync-dump-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
                 std::to_string(::getpid()) + ".tmp");
            const int rc = co_await net::co_spawn(
                storage.file_pool(),
                [&]() -> net::awaitable<int> {
                    co_return run_pg_tool("pg_dump", {"--format=custom", "--dbname", pool.dsn()},
                                          std::optional{temp.string()});
                },
                net::use_awaitable);
            if (rc != 0) {
                std::error_code ec;
                std::filesystem::remove(temp, ec);
                throw http::http_error{http::status::internal_server_error, "pg_dump failed",
                                       "exit status " + std::to_string(rc)};
            }
            response head{http::status::ok, 11};
            head.set(http::field::content_type, "application/octet-stream");
            co_return http::response::streamed(
                head.plain(), std::make_unique<file_source>(temp, storage.file_pool(), true));
        });

    // ---- restore: the fresh-server side ------------------------------------

    routes.add(http::verb::put, "/api/v1/admin/store/objects/{hash}",
               [&storage, require_admin, require_restore_mode](
                   const request& req, const params& p) -> http::net::awaitable<response> {
                   (void)co_await require_admin(req);
                   co_await require_restore_mode();
                   if (!valid_hash(p.at("hash"))) {
                       throw http::http_error{http::status::bad_request, "invalid object hash"};
                   }
                   const auto bytes =
                       store::as_bytes(std::string_view{req.body().data(), req.body().size()});
                   co_await storage.restore_put_object(p.at("hash"), bytes);
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::put, "/api/v1/admin/restore/db/{seq}",
               [&storage, require_admin, require_restore_mode](
                   const request& req, const params& p) -> http::net::awaitable<response> {
                   (void)co_await require_admin(req);
                   co_await require_restore_mode();
                   const std::string& seq_text = p.at("seq");
                   if (seq_text.empty() || seq_text.size() > 5 ||
                       !std::all_of(seq_text.begin(), seq_text.end(),
                                    [](unsigned char c) { return c >= '0' && c <= '9'; })) {
                       throw http::http_error{http::status::bad_request, "invalid piece sequence"};
                   }
                   const auto seq = static_cast<unsigned>(std::stoul(seq_text));
                   char name[32];
                   std::snprintf(name, sizeof(name), "db.dump.%05u", seq);
                   const auto bytes =
                       store::as_bytes(std::string_view{req.body().data(), req.body().size()});
                   co_await storage.stage_write(std::string{"restore/"} + name, bytes);
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::put, "/api/v1/admin/restore/key",
               [&storage, require_admin, require_restore_mode](
                   const request& req, const params&) -> http::net::awaitable<response> {
                   (void)co_await require_admin(req);
                   co_await require_restore_mode();
                   co_await storage.stage_write(
                       "master.key.restore",
                       store::as_bytes(std::string_view{req.body().data(), req.body().size()}));
                   response res{http::status::no_content, 11};
                   res.prepare_payload();
                   co_return res;
               });

    routes.add(http::verb::get, "/api/v1/admin/restore/status",
               [&pool, &storage, require_admin](const request& req,
                                                const params&) -> http::net::awaitable<response> {
                   (void)co_await require_admin(req);
                   const auto row =
                       co_await pool.query("SELECT (SELECT count(*) FROM users)::text, "
                                           "(SELECT count(*) FROM spaces)::text");
                   const auto& c = row.rows[0].cells;
                   const bool restore_mode = *c[0] == "1" && *c[1] == "0";
                   // Once finalize sealed the counts, the endpoint's caller
                   // (the CLI's 2 s poll) no longer needs a shard walk.
                   std::error_code seal_ec;
                   const bool sealed =
                       std::filesystem::exists(storage.root() / "restore" / "staged.json", seal_ec);
                   const auto staged = co_await storage.staged_state(!sealed);
                   json::array pieces;
                   std::uint64_t piece_bytes = 0;
                   for (const auto& [name, size] : staged.pieces) {
                       pieces.emplace_back(name);
                       piece_bytes += size;
                   }
                   // staged.json is finalize's seal; the page renders the
                   // Apply button only when it is present.
                   std::optional<json::value> finalized;
                   std::error_code ec;
                   const auto seal = storage.root() / "restore" / "staged.json";
                   if (std::filesystem::exists(seal, ec)) {
                       std::ifstream in{seal, std::ios::binary};
                       const std::string text{std::istreambuf_iterator<char>{in},
                                              std::istreambuf_iterator<char>{}};
                       try {
                           finalized = json::parse(text);
                       } catch (const std::exception&) {
                           // a torn seal is no seal: treat as unfinalized
                       }
                   }
                   co_return http::make_json(
                       http::status::ok,
                       json::object{{"restore_mode", restore_mode},
                                    {"staged",
                                     json::object{
                                         {"objects", staged.object_count},
                                         {"dump_pieces", staged.pieces.size()},
                                         {"dump_piece_bytes", piece_bytes},
                                         {"key_staged", staged.key_staged},
                                     }},
                                    {"finalized", finalized.has_value() ? json::value{*finalized}
                                                                        : json::value{}}});
               });

    // Finalize assembles the staged pieces and seals the declaration; the
    // admin page's Apply button is the only thing that arms the import.
    routes.add(
        http::verb::post, "/api/v1/admin/restore/finalize",
        [&storage, require_admin, require_restore_mode](
            const request& req, const params&) -> http::net::awaitable<response> {
            (void)co_await require_admin(req);
            co_await require_restore_mode();
            const auto body = http::require_object(req);
            const auto declared_size = static_cast<std::uint64_t>(body.at("dump_size").as_int64());
            const std::string declared_hash{body.at("dump_blake3").as_string()};
            const auto declared_objects = static_cast<std::uint64_t>(body.at("objects").as_int64());
            // The object count is the completeness gate: a failed upload must
            // never seal a restore that would rebuild an incomplete store.
            const auto staged = co_await storage.staged_state();
            if (staged.object_count != declared_objects) {
                throw http::http_error{http::status::unprocessable_entity, "Object count mismatch",
                                       "expected " + std::to_string(declared_objects) +
                                           ", server holds " + std::to_string(staged.object_count) +
                                           " — rerun the uploads"};
            }
            const auto assembled = co_await storage.restore_finalize();
            if (assembled != declared_hash) {
                std::error_code ec;
                std::filesystem::remove(storage.root() / "restore" / "db.dump", ec);
                throw http::http_error{http::status::unprocessable_entity, "Dump checksum mismatch",
                                       "assembled dump does not match the declared hash"};
            }
            std::error_code size_ec;
            const auto actual =
                std::filesystem::file_size(storage.root() / "restore" / "db.dump", size_ec);
            if (size_ec || actual != declared_size) {
                throw http::http_error{http::status::unprocessable_entity, "Dump size mismatch",
                                       "assembled dump does not match the declared size"};
            }
            json::object summary{{"dump_size", actual},
                                 {"dump_blake3", assembled},
                                 {"objects", staged.object_count},
                                 {"key_staged", staged.key_staged}};
            co_await storage.stage_write(
                "restore/staged.json", store::as_bytes(std::string_view{json::serialize(summary)}));
            co_return http::make_json(http::status::ok, std::move(summary));
        });

    routes.add(http::verb::post, "/api/v1/admin/restore/apply",
               [&pool, &storage, require_admin, require_restore_mode](
                   const request& req, const params&) -> http::net::awaitable<response> {
                   (void)co_await require_admin(req);
                   co_await require_restore_mode();
                   std::error_code ec;
                   const auto dump = storage.root() / "restore" / "db.dump";
                   const auto staged_json = storage.root() / "restore" / "staged.json";
                   if (!std::filesystem::exists(dump, ec) ||
                       !std::filesystem::exists(staged_json, ec)) {
                       throw http::http_error{http::status::conflict, "Nothing staged",
                                              "finalize a restore before applying it"};
                   }
                   // Idle pool connections hold no locks, so --clean can drop and
                   // recreate the schema under them; no named prepared statements
                   // exist in this codebase to go stale afterwards.
                   const int rc = co_await net::co_spawn(
                       storage.file_pool(),
                       [&]() -> net::awaitable<int> {
                           co_return run_pg_tool(
                               "pg_restore",
                               {"--clean", "--if-exists", "--dbname", pool.dsn(), dump.string()},
                               std::nullopt);
                       },
                       net::use_awaitable);
                   if (rc != 0) {
                       throw http::http_error{
                           http::status::internal_server_error, "pg_restore failed",
                           "exit status " + std::to_string(rc) +
                               " — a partial import is possible; "
                               "wipe the database back to a fresh install before retrying"};
                   }
                   co_await storage.apply_key_swap();
                   co_await storage.restore_stage_clear();
                   // Exit 42 right after the response flushes: the in-memory AEAD
                   // key is stale the moment master.key changed, so the process MUST
                   // restart; systemd's Restart=on-failure brings it back on the
                   // restored data.
                   net::co_spawn(
                       co_await net::this_coro::executor,
                       [this_restart = g_on_restart]() -> net::awaitable<void> {
                           net::steady_timer timer{co_await net::this_coro::executor};
                           timer.expires_after(std::chrono::milliseconds{500});
                           co_await timer.async_wait(net::use_awaitable);
                           if (this_restart) {
                               this_restart();
                           } else {
                               // The in-memory AEAD key is stale the moment
                               // master.key changed: exiting with code 42 (a failure
                               // to Restart=on-failure) is the deliberate restart.
                               std::exit(42);
                           }
                           co_return;
                       },
                       net::detached);
                   co_return http::make_json(http::status::ok,
                                             json::object{{"applied", true}, {"restarting", true}});
               });
}

#endif // !defined(_WIN32)

void wire_dr_routes(http::router& routes, db::pool& pool, store::store& storage,
                    std::function<void()> on_restart) {
#if defined(_WIN32)
    (void)routes;
    (void)pool;
    (void)storage;
    (void)on_restart;
#else
    g_on_restart = on_restart;
    wire_dr_routes_posix(routes, pool, storage, on_restart);
#endif
}

} // namespace ether::sync
