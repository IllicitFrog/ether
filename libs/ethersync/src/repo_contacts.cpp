// Contacts domain: the address-book space kind — people cards with the
// standard fields, optionally linked to an account on this server or a
// friend domain (shadow users live in the same users table with a domain).
#include "ether/sync/repo.hpp"
#include "repo_shared.hpp"

#include <ether/http/problem.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <boost/json.hpp>

#include <algorithm>

namespace store = ether::store;
namespace json = boost::json;

namespace ether::sync {

namespace auth = ether::auth;
namespace db = ether::db;
namespace http = ether::http;

namespace {

constexpr std::size_t kMaxValues = 8; // emails and phones per contact

// Newline-joined text[] round-trip: values are validated against line
// breaks, so array_to_string/string_to_array with chr(10) is exact.
std::vector<std::string> split_lines(const std::string& joined) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= joined.size()) {
        const std::size_t nl = joined.find('\n', start);
        const std::string line =
            joined.substr(start, nl == std::string::npos ? std::string::npos : nl - start);
        if (!line.empty()) {
            out.push_back(line);
        }
        if (nl == std::string::npos) {
            break;
        }
        start = nl + 1;
    }
    return out;
}

std::string join_lines(const std::vector<std::string>& values) {
    std::string out;
    for (std::size_t i = 0; i < values.size(); i++) {
        if (i > 0) {
            out += '\n';
        }
        out += values[i];
    }
    return out;
}

contact parse_contact(const db::row& row) {
    contact c;
    c.id = *row.cells[0];
    c.name = *row.cells[1];
    c.organization = *row.cells[2];
    c.emails = split_lines(*row.cells[3]);
    c.phones = split_lines(*row.cells[4]);
    c.address = *row.cells[5];
    c.birthday = *row.cells[6];
    c.notes = *row.cells[7];
    if (row.cells[8].has_value() && !row.cells[8]->empty()) {
        linked_account linked;
        linked.id = *row.cells[8];
        linked.username = *row.cells[9];
        linked.domain = *row.cells[10];
        linked.handle = *row.cells[11];
        linked.presence = *row.cells[12];
        c.linked = std::move(linked);
    }
    c.author = *row.cells[13];
    c.created_at = *row.cells[14];
    return c;
}

// The linked account joins for its display handle (user@domain for
// friend-domain shadows, the bare username for locals) and presence.
std::string contact_select() {
    return "SELECT c.id::text, c.name, c.organization, array_to_string(c.emails, chr(10)), "
           "array_to_string(c.phones, chr(10)), c.address, c.birthday, c.notes, "
           "u.id::text, u.username, u.domain, "
           "CASE WHEN u.id IS NULL THEN '' WHEN u.domain = '' THEN u.username "
           "ELSE u.username || '@' || u.domain END, "
           "CASE WHEN u.id IS NULL THEN '' ELSE " +
           presence_sql("u.id") +
           " END, "
           "c.author, c.created_at::text "
           "FROM contacts c LEFT JOIN users u ON u.id = c.linked_user_id ";
}

void apply_contact_rights(contact& c, access_role role, const auth::user& actor) {
    const bool elevated = can_manage(role, actor);
    c.can_delete = elevated || c.author == actor.username;
    c.can_edit = role >= access_role::editor || elevated || c.author == actor.username;
}

const contact_input& validate_contact(const contact_input& input) {
    if (input.name.empty() || input.name.size() > 200) {
        throw http::http_error{http::status::bad_request, "Invalid contact",
                               "name must be 1..200 characters"};
    }
    if (input.organization.size() > 200) {
        throw http::http_error{http::status::bad_request, "Invalid contact",
                               "organization must be at most 200 characters"};
    }
    if (input.address.size() > 500) {
        throw http::http_error{http::status::bad_request, "Invalid contact",
                               "address must be at most 500 characters"};
    }
    if (input.birthday.size() > 60) {
        throw http::http_error{http::status::bad_request, "Invalid contact",
                               "birthday must be at most 60 characters"};
    }
    if (input.notes.size() > 4000) {
        throw http::http_error{http::status::bad_request, "Invalid contact",
                               "notes must be at most 4000 characters"};
    }
    if (input.emails.size() > kMaxValues) {
        throw http::http_error{http::status::bad_request, "Invalid contact", "at most 8 emails"};
    }
    if (input.phones.size() > kMaxValues) {
        throw http::http_error{http::status::bad_request, "Invalid contact", "at most 8 phones"};
    }
    for (const auto& value : input.emails) {
        if (value.empty() || value.size() > 200 || value.find('\n') != std::string::npos ||
            value.find('\r') != std::string::npos) {
            throw http::http_error{http::status::bad_request, "Invalid contact",
                                   "email lines must be 1..200 characters without line breaks"};
        }
    }
    for (const auto& value : input.phones) {
        if (value.empty() || value.size() > 200 || value.find('\n') != std::string::npos ||
            value.find('\r') != std::string::npos) {
            throw http::http_error{http::status::bad_request, "Invalid contact",
                                   "phone lines must be 1..200 characters without line breaks"};
        }
    }
    return input;
}

// The linked account must exist, be active, and be one of the editor's
// friends: locals and federation shadows alike (shadows are rows in the same
// users table with a non-empty domain).
net::awaitable<void> validate_linked_user(db::pool& pool, const auth::user& actor,
                                          const std::string& user_id) {
    // Shape-check before the uuid cast: a malformed id would surface as an
    // opaque 500 from Postgres instead of a clean 400.
    const bool uuid_shaped =
        user_id.size() == 36 && user_id[8] == '-' && user_id[13] == '-' && user_id[18] == '-' &&
        user_id[23] == '-' &&
        user_id.find_first_not_of("0123456789abcdefABCDEF-") == std::string::npos;
    if (!uuid_shaped) {
        throw http::http_error{http::status::bad_request, "Invalid contact",
                               "linked_user_id must be an account id"};
    }
    auto rows = co_await pool.query(
        "SELECT 1 FROM users WHERE id = $1::uuid AND NOT disabled AND deleted_at IS NULL",
        {user_id});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::bad_request, "Invalid contact",
                               "linked_user_id must be an account on this server or a friend "
                               "domain"};
    }
    // Your own account is linkable (a self card); anyone else must be a
    // friend.
    if (user_id != actor.id && !(co_await are_friends(pool, actor.id, user_id))) {
        throw http::http_error{http::status::forbidden, "Forbidden",
                               "contacts can only be linked to friends"};
    }
}

} // namespace

net::awaitable<std::vector<contact>> list_contacts(db::pool& pool, const auth::user& actor,
                                                   std::string_view sid, std::string_view q) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query(
        contact_select() +
            "WHERE c.space_id = $1::uuid "
            "AND ($2 = '' OR c.name ILIKE '%' || $2 || '%' "
            "OR c.organization ILIKE '%' || $2 || '%' "
            "OR EXISTS (SELECT 1 FROM unnest(c.emails) AS e WHERE e ILIKE '%' || $2 || '%')) "
            "ORDER BY lower(c.name) LIMIT 500",
        {std::string{sid}, std::string{q}});
    std::vector<contact> out;
    for (const auto& row : rows.rows) {
        auto c = parse_contact(row);
        apply_contact_rights(c, role, actor);
        out.push_back(std::move(c));
    }
    co_return out;
}

net::awaitable<contact> create_contact(db::pool& pool, const auth::user& actor,
                                       std::string_view sid, contact_input input) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    validate_contact(input);
    if (input.linked_user_id.has_value()) {
        co_await validate_linked_user(pool, actor, *input.linked_user_id);
    }
    auto rows = co_await pool.query(
        "INSERT INTO contacts (space_id, name, organization, emails, phones, address, "
        "birthday, notes, linked_user_id, author) "
        "VALUES ($1::uuid, $2, $3, "
        "COALESCE(string_to_array(NULLIF($4, ''), chr(10)), '{}')::text[], "
        "COALESCE(string_to_array(NULLIF($5, ''), chr(10)), '{}')::text[], "
        "$6, $7, $8, $9::uuid, $10) RETURNING id::text",
        {std::string{sid}, input.name, input.organization, join_lines(input.emails),
         join_lines(input.phones), input.address, input.birthday, input.notes, input.linked_user_id,
         actor.username});
    co_return co_await get_contact(pool, actor, sid, *rows.rows[0].cells[0]);
}

net::awaitable<contact> get_contact(db::pool& pool, const auth::user& actor, std::string_view sid,
                                    std::string_view cid) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows =
        co_await pool.query(contact_select() + "WHERE c.id = $1::uuid AND c.space_id = $2::uuid",
                            {std::string{cid}, std::string{sid}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Contact not found"};
    }
    contact c = parse_contact(rows.rows[0]);
    apply_contact_rights(c, role, actor);
    co_return c;
}

net::awaitable<contact> update_contact(db::pool& pool, const auth::user& actor,
                                       std::string_view sid, std::string_view cid,
                                       contact_input input) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    validate_contact(input);
    if (input.linked_user_id.has_value()) {
        co_await validate_linked_user(pool, actor, *input.linked_user_id);
    }
    auto existing = co_await pool.query("SELECT author FROM contacts "
                                        "WHERE id = $1::uuid AND space_id = $2::uuid",
                                        {std::string{cid}, std::string{sid}});
    if (existing.rows.empty()) {
        throw http::http_error{http::status::not_found, "Contact not found"};
    }
    contact probe;
    probe.author = *existing.rows[0].cells[0];
    apply_contact_rights(probe, role, actor);
    if (!probe.can_edit) {
        throw http::http_error{http::status::forbidden, "Forbidden",
                               "only the author or a space editor can edit this contact"};
    }
    co_await pool.query(
        "UPDATE contacts SET name = $1, organization = $2, "
        "emails = COALESCE(string_to_array(NULLIF($3, ''), chr(10)), '{}')::text[], "
        "phones = COALESCE(string_to_array(NULLIF($4, ''), chr(10)), '{}')::text[], "
        "address = $5, birthday = $6, notes = $7, linked_user_id = $8::uuid, "
        "updated_at = now() WHERE id = $9::uuid AND space_id = $10::uuid RETURNING 1",
        {input.name, input.organization, join_lines(input.emails), join_lines(input.phones),
         input.address, input.birthday, input.notes, input.linked_user_id, std::string{cid},
         std::string{sid}});
    co_return co_await get_contact(pool, actor, sid, cid);
}

net::awaitable<void> delete_contact(db::pool& pool, const auth::user& actor, std::string_view sid,
                                    std::string_view cid) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query(
        "DELETE FROM contacts WHERE id = $1::uuid AND space_id = $2::uuid "
        "AND ($3 OR author = $4 OR $5) RETURNING 1",
        {std::string{cid}, std::string{sid}, role >= access_role::owner ? "true" : "false",
         actor.username, actor.role == "admin" ? "true" : "false"});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Contact not found"};
    }
    co_return;
}

} // namespace ether::sync
