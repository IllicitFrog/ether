// Recipe book domain: recipes, books, tags and images for recipe spaces.
#include "ether/sync/repo.hpp"
#include "ether/sync/scraper.hpp"
#include "repo_shared.hpp"

#include <ether/content/hash.hpp>
#include <ether/http/problem.hpp>
#include <ether/image/image.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <boost/json.hpp>

#include <algorithm>
#include <array>
#include <exception>
#include <span>
#include <stdexcept>

namespace store = ether::store;
namespace json = boost::json;
namespace image = ether::image;

namespace ether::sync {

namespace auth = ether::auth;
namespace db = ether::db;
namespace http = ether::http;

namespace {

std::vector<std::string> split_tags(const std::string& joined) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= joined.size()) {
        const std::size_t comma = joined.find(',', start);
        const std::string tag =
            joined.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        if (!tag.empty()) {
            out.push_back(tag);
        }
        if (comma == std::string::npos) {
            break;
        }
        start = comma + 1;
    }
    return out;
}

// image_urls are stored as a text[] joined by newline for transfer.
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

// Nutrition is a jsonb array of {label, value} rows, order preserved.
std::vector<std::pair<std::string, std::string>> parse_nutrition(const std::string& text) {
    std::vector<std::pair<std::string, std::string>> out;
    boost::system::error_code ec;
    const auto parsed = json::parse(text, ec);
    if (ec || !parsed.is_array()) {
        return out;
    }
    for (const auto& item : parsed.as_array()) {
        if (!item.is_object()) {
            continue;
        }
        const auto& obj = item.as_object();
        const auto* label = obj.if_contains("label");
        const auto* value = obj.if_contains("value");
        if (label != nullptr && value != nullptr && label->is_string() && value->is_string()) {
            out.emplace_back(std::string{label->as_string()}, std::string{value->as_string()});
        }
    }
    return out;
}

std::string nutrition_json(const std::vector<std::pair<std::string, std::string>>& rows) {
    json::array out;
    for (const auto& [label, value] : rows) {
        out.push_back(json::object{{"label", label}, {"value", value}});
    }
    return json::serialize(out);
}

recipe parse_recipe(const db::row& row) {
    recipe r;
    r.id = *row.cells[0];
    r.book_ids = split_tags(*row.cells[1]); // same comma-joined convention as tags
    r.title = *row.cells[2];
    r.description = *row.cells[3];
    const auto json_list = [](const std::string& text) {
        std::vector<std::string> out;
        boost::system::error_code ec;
        const auto parsed = json::parse(text, ec);
        if (!ec && parsed.is_array()) {
            for (const auto& item : parsed.as_array()) {
                if (item.is_string()) {
                    out.push_back(std::string{item.as_string()});
                }
            }
        }
        return out;
    };
    r.ingredients = json_list(*row.cells[4]);
    r.steps = json_list(*row.cells[5]);
    for (const auto& tag : split_tags(*row.cells[6])) {
        r.tags.push_back(tag);
    }
    r.servings = *row.cells[7];
    if (row.cells[8].has_value() && !row.cells[8]->empty()) {
        r.prep_minutes = std::stoi(*row.cells[8]);
    }
    if (row.cells[9].has_value() && !row.cells[9]->empty()) {
        r.cook_minutes = std::stoi(*row.cells[9]);
    }
    r.source_url = *row.cells[10];
    for (const auto& url : split_lines(*row.cells[11])) {
        if (!url.empty()) {
            r.image_urls.push_back(url);
        }
    }
    r.nutrition = parse_nutrition(*row.cells[14]);
    r.author = *row.cells[12];
    r.created_at = *row.cells[13];
    return r;
}

constexpr auto kRecipeSelect =
    "SELECT r.id::text, "
    "COALESCE((SELECT string_agg(m.book_id::text, ',') FROM recipe_book_members m "
    "WHERE m.recipe_id = r.id), ''), "
    "r.title, r.description, r.ingredients::text, r.steps::text, "
    "array_to_string(r.tags, ','), r.servings, r.prep_minutes::text, r.cook_minutes::text, "
    "r.source_url, array_to_string(r.image_urls, chr(10)), r.author, "
    "r.created_at::text, r.nutrition::text FROM recipes r ";

constexpr std::size_t kMaxIngredients = 100;
constexpr std::size_t kMaxSteps = 100;
constexpr std::size_t kMaxTags = 20;

// Tags double as a postgres array literal parameter, so the charset is closed.
bool valid_tag(std::string_view tag) {
    return !tag.empty() && tag.size() <= 30 &&
           tag.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789 -") ==
               std::string_view::npos;
}

// A postgres text[] literal, elements always quoted and escaped: image_urls
// are arbitrary http links where a bare comma or quote would corrupt the array.
std::string text_array_literal(const std::vector<std::string>& items) {
    std::string out = "{";
    for (std::size_t i = 0; i < items.size(); i++) {
        if (i > 0) {
            out += ',';
        }
        out += '"';
        for (const char c : items[i]) {
            if (c == '"' || c == '\\') {
                out += '\\';
            }
            out += c;
        }
        out += '"';
    }
    return out + "}";
}

constexpr std::size_t kMaxBooksPerRecipe = 20;

// One canonical spelling per concept: lowercase, single inner spaces, no
// edge spaces or hyphens, de-duplicated. " Cake " and "cake" unify here.
std::vector<std::string> canonical_tags(std::vector<std::string> tags) {
    std::vector<std::string> out;
    for (auto& tag : tags) {
        std::string cleaned;
        bool last_space = true; // eats leading spaces too
        for (const char c : tag) {
            const char lower = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (lower == ' ') {
                if (!last_space) {
                    cleaned.push_back(' ');
                    last_space = true;
                }
            } else {
                cleaned.push_back(lower);
                last_space = false;
            }
        }
        while (!cleaned.empty() && (cleaned.back() == ' ' || cleaned.back() == '-')) {
            cleaned.pop_back();
        }
        cleaned.erase(0, cleaned.find_first_not_of('-'));
        if (!cleaned.empty() && std::find(out.begin(), out.end(), cleaned) == out.end()) {
            out.push_back(std::move(cleaned));
        }
    }
    return out;
}

constexpr std::size_t kMaxRecipeImageBytes = 8 * 1024 * 1024;

// Uploaded recipe pictures are served from inside the API; scraped ones are
// plain http(s) links. Both spellings are allowed in image_url.
bool valid_recipe_image_url(std::string_view url) {
    if (url.starts_with("/api/v1/spaces/") && url.size() <= 200) {
        return true;
    }
    return (url.starts_with("http://") || url.starts_with("https://")) && url.size() <= 2000;
}

const recipe_input& validate_recipe(const recipe_input& input) {
    if (input.title.empty() || input.title.size() > 200) {
        throw http::http_error{http::status::bad_request, "Invalid recipe",
                               "title must be 1..200 characters"};
    }
    // Notes are rich text (the board editor's HTML); verbose markup gets the
    // same 32 KB ceiling as board post bodies.
    if (input.description.size() > 32 * 1024) {
        throw http::http_error{http::status::bad_request, "Invalid recipe",
                               "description must be at most 32768 characters"};
    }
    if (input.ingredients.size() > kMaxIngredients) {
        throw http::http_error{http::status::bad_request, "Invalid recipe",
                               "at most 100 ingredients"};
    }
    for (const auto& ingredient : input.ingredients) {
        if (ingredient.size() > 500) {
            throw http::http_error{http::status::bad_request, "Invalid recipe",
                                   "ingredient lines must be at most 500 characters"};
        }
    }
    if (input.steps.size() > kMaxSteps) {
        throw http::http_error{http::status::bad_request, "Invalid recipe", "at most 100 steps"};
    }
    for (const auto& step : input.steps) {
        if (step.size() > 4000) {
            throw http::http_error{http::status::bad_request, "Invalid recipe",
                                   "step lines must be at most 4000 characters"};
        }
    }
    if (input.tags.size() > kMaxTags) {
        throw http::http_error{http::status::bad_request, "Invalid recipe", "at most 20 tags"};
    }
    for (const auto& tag : input.tags) {
        if (!valid_tag(tag)) {
            throw http::http_error{
                http::status::bad_request, "Invalid tag",
                "tags are 1..30 characters of lowercase letters, digits, spaces and hyphens"};
        }
    }
    if (input.servings.size() > 50) {
        throw http::http_error{http::status::bad_request, "Invalid recipe",
                               "servings must be at most 50 characters"};
    }
    if (input.source_url.size() > 2000 ||
        (!input.source_url.empty() && !input.source_url.starts_with("http://") &&
         !input.source_url.starts_with("https://"))) {
        throw http::http_error{http::status::bad_request, "Invalid recipe",
                               "source_url must be http(s) and under 2000 characters"};
    }
    if (input.image_urls.size() > 8) {
        throw http::http_error{http::status::bad_request, "Invalid recipe",
                               "at most 8 pictures per recipe"};
    }
    for (const std::string_view url : input.image_urls) {
        if (!valid_recipe_image_url(url)) {
            throw http::http_error{http::status::bad_request, "Invalid recipe",
                                   "pictures must be uploaded images or http(s) links"};
        }
    }
    if (input.nutrition.size() > 16) {
        throw http::http_error{http::status::bad_request, "Invalid recipe",
                               "at most 16 nutrition rows"};
    }
    for (const auto& [label, value] : input.nutrition) {
        if (label.empty() || label.size() > 30 || value.empty() || value.size() > 60) {
            throw http::http_error{http::status::bad_request, "Invalid recipe",
                                   "nutrition labels are 1..30 and values 1..60 characters"};
        }
    }
    if (input.book_ids.size() > kMaxBooksPerRecipe) {
        throw http::http_error{http::status::bad_request, "Invalid recipe",
                               "a recipe can be filed in at most 20 books"};
    }
    return input;
}

// Every book a recipe is filed into must belong to the same space.
net::awaitable<void> validate_book_ids(db::pool& pool, std::string_view sid,
                                       const std::vector<std::string>& book_ids) {
    if (book_ids.empty()) {
        co_return;
    }
    std::string literal = "{";
    for (std::size_t i = 0; i < book_ids.size(); i++) {
        if (i > 0) {
            literal += ",";
        }
        literal += book_ids[i];
    }
    literal += "}";
    auto rows = co_await pool.query(
        "SELECT count(*) FROM recipe_books WHERE space_id = $1::uuid AND id = ANY($2::uuid[])",
        {std::string{sid}, literal});
    if (std::stoll(*rows.rows[0].cells[0]) != static_cast<std::int64_t>(book_ids.size())) {
        throw http::http_error{http::status::bad_request, "Invalid recipe",
                               "book_ids must be books in this space"};
    }
    co_return;
}

void apply_recipe_rights(recipe& r, access_role role, const auth::user& actor) {
    const bool elevated = can_manage(role, actor);
    r.can_delete = elevated || r.author == actor.username;
    r.can_edit = role >= access_role::editor || elevated || r.author == actor.username;
}

// Drops the uploaded picture an internal image_url points at and releases its
// chunk. External links are ignored.
net::awaitable<void> forget_recipe_image(db::pool& pool, store::store& storage,
                                         std::string_view sid, std::string_view image_url) {
    constexpr std::string_view kPrefix = "/api/v1/spaces/";
    const std::string_view url{image_url};
    if (!url.starts_with(kPrefix)) {
        co_return;
    }
    const std::size_t last = url.rfind('/');
    if (last == std::string_view::npos || last + 37 != url.size()) {
        co_return; // not an id-shaped recipe-images path
    }
    const std::string image_id{url.substr(last + 1)};
    // Lowercase uuids only: a crafted 36-character suffix would fail the
    // query's uuid cast as a 500 on update or delete.
    if (image_id.find_first_not_of("0123456789abcdef-") != std::string::npos) {
        co_return;
    }
    // Only drop the picture when no recipe in the space still references it:
    // image ids travel in recipe bodies, and dropping a sibling recipe's
    // picture by id was an editor-visible destruct act. Billing follows the
    // same decision.
    auto rows =
        co_await pool.query("DELETE FROM recipe_images WHERE id = $1::uuid AND space_id = $2::uuid "
                            "AND NOT EXISTS (SELECT 1 FROM recipes r WHERE r.space_id = $2::uuid "
                            "AND EXISTS (SELECT 1 FROM unnest(r.image_urls) AS u WHERE u LIKE "
                            "'%' || $1)) "
                            "RETURNING encode(chunk_hash, 'hex'), size::text",
                            {image_id, std::string{sid}});
    for (const auto& row : rows.rows) {
        co_await storage.dec_ref(*row.cells[0]);
        co_await pool.query("UPDATE users SET used_bytes = used_bytes - $1 WHERE id = "
                            "(SELECT owner_id FROM spaces WHERE id = $2::uuid)",
                            {row.cells[1].value_or("0"), std::string{sid}});
    }
    co_return;
}

json::value string_list(const std::vector<std::string>& items) {
    json::array out;
    for (const auto& item : items) {
        out.push_back(json::value{item});
    }
    return out;
}

} // namespace

net::awaitable<std::vector<recipe>> list_recipes(db::pool& pool, const auth::user& actor,
                                                 std::string_view sid, std::string_view q,
                                                 std::string_view tag, std::string_view book,
                                                 std::int64_t limit) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    std::string book_filter{book};
    if (book_filter.empty()) {
        book_filter = "all";
    }
    auto rows = co_await pool.query(
        std::string{kRecipeSelect} +
            "WHERE r.space_id = $1::uuid "
            // Notes are HTML: match on the stripped text so markup never
            // satisfies (or clutters) a plain-word search.
            "AND ($2 = '' OR r.title ILIKE '%' || $2 || '%' OR regexp_replace(r.description, "
            "'<[^>]*>', ' ', 'g') ILIKE '%' || $2 || '%') "
            "AND ($3 = '' OR $3 = ANY(r.tags)) "
            "AND ($4 = 'all' OR ($4 = 'none' AND NOT EXISTS (SELECT 1 FROM recipe_book_members m "
            "WHERE m.recipe_id = r.id)) OR EXISTS (SELECT 1 FROM recipe_book_members m WHERE "
            "m.recipe_id = r.id AND m.book_id::text = $4)) "
            "ORDER BY r.created_at DESC LIMIT $5::bigint",
        {[&] {
            std::vector<std::optional<std::string>> params;
            params.reserve(5);
            params.emplace_back(std::string{sid});
            params.emplace_back(std::string{q});
            params.emplace_back(std::string{tag});
            params.emplace_back(std::move(book_filter));
            params.emplace_back(std::to_string(limit));
            return params;
        }()});
    std::vector<recipe> out;
    for (const auto& row : rows.rows) {
        auto r = parse_recipe(row);
        apply_recipe_rights(r, role, actor);
        out.push_back(std::move(r));
    }
    co_return out;
}

net::awaitable<recipe> create_recipe(db::pool& pool, const auth::user& actor, std::string_view sid,
                                     recipe_input input) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    input.tags = canonical_tags(std::move(input.tags));
    validate_recipe(input);
    co_await validate_book_ids(pool, sid, input.book_ids);
    std::string rid;
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        auto rows = co_await tx.query(
            "INSERT INTO recipes (space_id, title, description, ingredients, steps, tags, "
            "servings, prep_minutes, cook_minutes, source_url, image_urls, nutrition, "
            "author) "
            "VALUES ($1::uuid, $2, $3, $4::jsonb, $5::jsonb, $6::text[], $7, $8, $9, $10, "
            "$11::text[], $12::jsonb, $13) RETURNING id::text",
            {[&] {
                std::vector<std::optional<std::string>> params;
                params.reserve(13);
                params.emplace_back(std::string{sid});
                params.emplace_back(input.title);
                params.emplace_back(input.description);
                params.emplace_back(json::serialize(string_list(input.ingredients)));
                params.emplace_back(json::serialize(string_list(input.steps)));
                params.emplace_back(text_array_literal(input.tags));
                params.emplace_back(input.servings);
                params.emplace_back(
                    input.prep_minutes.has_value()
                        ? std::optional<std::string>{std::to_string(*input.prep_minutes)}
                        : std::nullopt);
                params.emplace_back(
                    input.cook_minutes.has_value()
                        ? std::optional<std::string>{std::to_string(*input.cook_minutes)}
                        : std::nullopt);
                params.emplace_back(input.source_url);
                params.emplace_back(text_array_literal(input.image_urls));
                params.emplace_back(nutrition_json(input.nutrition));
                params.emplace_back(actor.username);
                return params;
            }()});
        rid = *rows.rows[0].cells[0];
        for (const auto& book_id : input.book_ids) {
            co_await tx.query("INSERT INTO recipe_book_members (recipe_id, book_id) "
                              "VALUES ($1::uuid, $2::uuid) ON CONFLICT DO NOTHING",
                              {rid, book_id});
        }
        co_return;
    });
    co_return co_await get_recipe(pool, actor, sid, rid);
}

net::awaitable<recipe> get_recipe(db::pool& pool, const auth::user& actor, std::string_view sid,
                                  std::string_view rid) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query(std::string{kRecipeSelect} +
                                        "WHERE r.id = $1::uuid AND r.space_id = $2::uuid",
                                    {std::string{rid}, std::string{sid}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Recipe not found"};
    }
    recipe r = parse_recipe(rows.rows[0]);
    apply_recipe_rights(r, role, actor);
    co_return r;
}

net::awaitable<recipe> update_recipe(db::pool& pool, store::store& storage, const auth::user& actor,
                                     std::string_view sid, std::string_view rid,
                                     recipe_input input) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    input.tags = canonical_tags(std::move(input.tags));
    validate_recipe(input);
    co_await validate_book_ids(pool, sid, input.book_ids);
    auto existing =
        co_await pool.query("SELECT author, array_to_string(image_urls, chr(10)) FROM recipes "
                            "WHERE id = $1::uuid AND space_id = $2::uuid",
                            {std::string{rid}, std::string{sid}});
    if (existing.rows.empty()) {
        throw http::http_error{http::status::not_found, "Recipe not found"};
    }
    const std::vector<std::string> old_images = split_lines(*existing.rows[0].cells[1]);
    recipe probe;
    probe.author = *existing.rows[0].cells[0];
    apply_recipe_rights(probe, role, actor);
    if (!probe.can_edit) {
        throw http::http_error{http::status::forbidden, "Forbidden",
                               "only the author or a space editor can edit this recipe"};
    }
    co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
        auto rows = co_await tx.query(
            "UPDATE recipes SET title = $1, description = $2, ingredients = $3::jsonb, "
            "steps = $4::jsonb, tags = $5::text[], servings = $6, prep_minutes = $7, "
            "cook_minutes = $8, source_url = $9, image_urls = $10::text[], "
            "nutrition = $11::jsonb WHERE id = $12::uuid AND space_id = $13::uuid RETURNING 1",
            {[&] {
                std::vector<std::optional<std::string>> params;
                params.reserve(13);
                params.emplace_back(input.title);
                params.emplace_back(input.description);
                params.emplace_back(json::serialize(string_list(input.ingredients)));
                params.emplace_back(json::serialize(string_list(input.steps)));
                params.emplace_back(text_array_literal(input.tags));
                params.emplace_back(input.servings);
                params.emplace_back(
                    input.prep_minutes.has_value()
                        ? std::optional<std::string>{std::to_string(*input.prep_minutes)}
                        : std::nullopt);
                params.emplace_back(
                    input.cook_minutes.has_value()
                        ? std::optional<std::string>{std::to_string(*input.cook_minutes)}
                        : std::nullopt);
                params.emplace_back(input.source_url);
                params.emplace_back(text_array_literal(input.image_urls));
                params.emplace_back(nutrition_json(input.nutrition));
                params.emplace_back(std::string{rid});
                params.emplace_back(std::string{sid});
                return params;
            }()});
        if (rows.rows.empty()) {
            throw http::http_error{http::status::not_found, "Recipe not found"};
        }
        // Membership is rewritten wholesale: the input lists every book.
        co_await tx.query("DELETE FROM recipe_book_members WHERE recipe_id = $1::uuid",
                          {std::string{rid}});
        for (const auto& book_id : input.book_ids) {
            co_await tx.query("INSERT INTO recipe_book_members (recipe_id, book_id) "
                              "VALUES ($1::uuid, $2::uuid) ON CONFLICT DO NOTHING",
                              {std::string{rid}, book_id});
        }
        co_return;
    });
    for (const auto& url : old_images) {
        if (std::find(input.image_urls.begin(), input.image_urls.end(), url) ==
            input.image_urls.end()) {
            co_await forget_recipe_image(pool, storage, sid, url);
        }
    }
    co_return co_await get_recipe(pool, actor, sid, rid);
}

net::awaitable<void> delete_recipe(db::pool& pool, store::store& storage, const auth::user& actor,
                                   std::string_view sid, std::string_view rid) {
    const access_role role = co_await role_on_space(pool, actor, sid);
    if (role < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query(
        "DELETE FROM recipes WHERE id = $1::uuid AND space_id = $2::uuid "
        "AND ($3 OR author = $4 OR $5) "
        "RETURNING array_to_string(image_urls, chr(10))",
        {std::string{rid}, std::string{sid}, role >= access_role::owner ? "true" : "false",
         actor.username, actor.role == "admin" ? "true" : "false"});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Recipe not found"};
    }
    for (const auto& url : split_lines(*rows.rows[0].cells[0])) {
        co_await forget_recipe_image(pool, storage, sid, url);
    }
    co_return;
}

net::awaitable<std::vector<recipe_book>> list_recipe_books(db::pool& pool, const auth::user& actor,
                                                           std::string_view sid) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows =
        co_await pool.query("SELECT b.id::text, b.name, "
                            "(SELECT count(*) FROM recipe_book_members m "
                            "WHERE m.book_id = b.id)::text "
                            "FROM recipe_books b WHERE b.space_id = $1::uuid ORDER BY b.name",
                            {std::string{sid}});
    std::vector<recipe_book> out;
    for (const auto& row : rows.rows) {
        out.push_back(recipe_book{
            .id = *row.cells[0], .name = *row.cells[1], .recipes = std::stoll(*row.cells[2])});
    }
    co_return out;
}

net::awaitable<recipe_book> create_recipe_book(db::pool& pool, const auth::user& actor,
                                               std::string_view sid, std::string_view name) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    validate_name(name);
    auto rows =
        co_await pool.query("INSERT INTO recipe_books (space_id, name) VALUES ($1::uuid, $2) "
                            "RETURNING id::text, name, '0'::text",
                            {std::string{sid}, std::string{name}});
    const auto& r = rows.rows[0].cells;
    co_return recipe_book{.id = *r[0], .name = *r[1], .recipes = 0};
}

net::awaitable<void> delete_recipe_book(db::pool& pool, const auth::user& actor,
                                        std::string_view sid, std::string_view bid) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    // Deleting a book leaves its recipes in place; memberships cascade away.
    auto rows = co_await pool.query(
        "DELETE FROM recipe_books WHERE id = $1::uuid AND space_id = $2::uuid RETURNING 1",
        {std::string{bid}, std::string{sid}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Book not found"};
    }
    co_return;
}

net::awaitable<recipe_image> upload_recipe_image(db::pool& pool, store::store& storage,
                                                 const auth::user& actor, std::string_view sid,
                                                 std::string_view mime,
                                                 std::span<const std::byte> bytes) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    static constexpr std::array<std::string_view, 5> kMimes{"image/jpeg", "image/png", "image/webp",
                                                            "image/gif", "image/avif"};
    if (std::ranges::find(kMimes, mime) == kMimes.end()) {
        throw http::http_error{http::status::bad_request, "Unsupported image type",
                               "use jpeg, png, webp, gif or avif"};
    }
    if (bytes.empty() || bytes.size() > kMaxRecipeImageBytes) {
        throw http::http_error{http::status::bad_request, "Invalid image",
                               "image must be between 1 byte and 8 MiB"};
    }
    // Recipe pictures share the owner's quota — unbilled they were an uncapped
    // storage side door; any failure after inc_ref releases the ref again.
    const std::string hash = co_await storage.ingest_plain(bytes);
    co_await storage.inc_ref(hash);
    std::string image_id;
    std::string size_text;
    std::exception_ptr failure;
    try {
        const auto billing = co_await pool.query(
            "SELECT owner_id::text FROM spaces WHERE id = $1::uuid", {std::string{sid}});
        if (billing.rows.empty()) {
            throw http::http_error{http::status::not_found, "Space not found"};
        }
        const std::string billing_id = *billing.rows[0].cells[0];
        co_await pool.with_transaction([&](db::session& tx) -> net::awaitable<void> {
            // Same atomic conditional charge commits use: concurrent uploads
            // cannot both squeeze past a nearly-full budget.
            const auto charged = co_await tx.query(
                "UPDATE users SET used_bytes = used_bytes + $1 WHERE id = $2::uuid "
                "AND (quota_bytes = 0 OR used_bytes + $1::bigint <= quota_bytes) RETURNING 1",
                {std::to_string(bytes.size()), billing_id});
            if (charged.rows.empty()) {
                throw http::http_error{http::status::payload_too_large, "Quota exceeded",
                                       "image would exceed the storage quota"};
            }
            const auto inserted = co_await tx.query(
                "INSERT INTO recipe_images (space_id, mime, size, chunk_hash, uploaded_by) "
                "VALUES ($1::uuid, $2, $3, decode($4, 'hex'), $5) "
                "RETURNING id::text, size::text",
                {std::string{sid}, std::string{mime}, std::to_string(bytes.size()), hash,
                 actor.username});
            image_id = *inserted.rows[0].cells[0];
            size_text = *inserted.rows[0].cells[1];
        });
    } catch (...) {
        // A coroutine may not co_await inside a catch handler: park the
        // failure, release the ref, then rethrow.
        failure = std::current_exception();
    }
    if (failure != nullptr) {
        co_await storage.dec_ref(hash);
        std::rethrow_exception(failure);
    }
    co_return recipe_image{
        .id = image_id, .mime = std::string{mime}, .size = std::stoll(size_text)};
}

net::awaitable<std::vector<tag_usage>> list_recipe_tags(db::pool& pool, const auth::user& actor,
                                                        std::string_view sid) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query("SELECT t, count(*)::text FROM recipes r, unnest(r.tags) AS t "
                                    "WHERE r.space_id = $1::uuid GROUP BY t "
                                    "ORDER BY count(*) DESC, t LIMIT 500",
                                    {std::string{sid}});
    std::vector<tag_usage> out;
    for (const auto& row : rows.rows) {
        out.push_back(tag_usage{.tag = *row.cells[0], .recipes = std::stoll(*row.cells[1])});
    }
    co_return out;
}

net::awaitable<std::int64_t> rename_recipe_tag(db::pool& pool, const auth::user& actor,
                                               std::string_view sid, std::string_view from,
                                               std::string_view to) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    const std::vector<std::string> target_tags = canonical_tags({std::string{to}});
    if (target_tags.empty() || !valid_tag(target_tags.front())) {
        throw http::http_error{
            http::status::bad_request, "Invalid tag",
            "tags are 1..30 characters of lowercase letters, digits, spaces and hyphens"};
    }
    // Renaming onto an existing tag merges: arrays re-aggregate distinct.
    auto rows =
        co_await pool.query("UPDATE recipes r SET tags = (SELECT array_agg(DISTINCT t) FROM "
                            "(SELECT unnest(array_remove(r.tags, $2)) AS t UNION ALL "
                            "SELECT $3 WHERE $2 = ANY(r.tags)) s) "
                            "WHERE r.space_id = $1::uuid AND $2 = ANY(r.tags) RETURNING 1",
                            {std::string{sid}, std::string{from}, target_tags.front()});
    co_return static_cast<std::int64_t>(rows.rows.size());
}

net::awaitable<std::int64_t> delete_recipe_tag(db::pool& pool, const auth::user& actor,
                                               std::string_view sid, std::string_view tag) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::editor) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query(
        "UPDATE recipes SET tags = COALESCE(array_remove(tags, $2), '{}'::text[]) "
        "WHERE space_id = $1::uuid AND $2 = ANY(tags) RETURNING 1",
        {std::string{sid}, std::string{tag}});
    co_return static_cast<std::int64_t>(rows.rows.size());
}

net::awaitable<recipe_image_data> recipe_image_content(db::pool& pool, store::store& storage,
                                                       const auth::user& actor,
                                                       std::string_view sid, std::string_view iid) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    auto rows = co_await pool.query("SELECT mime, encode(chunk_hash, 'hex') FROM recipe_images "
                                    "WHERE id = $1::uuid AND space_id = $2::uuid",
                                    {std::string{iid}, std::string{sid}});
    if (rows.rows.empty()) {
        throw http::http_error{http::status::not_found, "Image not found"};
    }
    co_return recipe_image_data{.mime = *rows.rows[0].cells[0],
                                .bytes = co_await storage.get(*rows.rows[0].cells[1])};
}

namespace {
int thumb_nibble(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    return -1;
}
} // namespace

net::awaitable<recipe_image_data> recipe_image_thumb(db::pool& pool, store::store& storage,
                                                     const auth::user& actor, std::string_view sid,
                                                     std::string_view iid, int size) {
    if ((co_await role_on_space(pool, actor, sid)) < access_role::viewer) {
        throw http::http_error{http::status::forbidden, "Forbidden", "not your space"};
    }
    const int thumb_size = size == 1024 ? 1024 : 256;
    auto cached = co_await pool.query("SELECT encode(content, 'hex') FROM recipe_thumbnails "
                                      "WHERE image_id = $1::uuid AND size = $2",
                                      {std::string{iid}, std::to_string(thumb_size)});
    if (!cached.rows.empty() && cached.rows[0].cells[0].has_value()) {
        const std::string& hex = *cached.rows[0].cells[0];
        std::vector<std::byte> out;
        out.reserve(hex.size() / 2);
        for (std::size_t i = 0; i + 1 < hex.size(); i += 2) {
            const int hi = thumb_nibble(hex[i]);
            const int lo = thumb_nibble(hex[i + 1]);
            if (hi < 0 || lo < 0) {
                break;
            }
            out.push_back(static_cast<std::byte>((hi << 4) | lo));
        }
        if (out.size() == hex.size() / 2 && !out.empty()) {
            co_return recipe_image_data{.mime = "image/jpeg", .bytes = std::move(out)};
        }
    }
    // First request for this picture: re-encode once from the original and
    // cache beside the image row (recipe images have no versions to key on).
    const auto content = co_await recipe_image_content(pool, storage, actor, sid, iid);
    const auto thumb = image::make_thumbnail(content.bytes, thumb_size);
    if (!thumb.has_value()) {
        throw http::http_error{http::status::not_found, "Not an image"};
    }
    static const char* kDigits = "0123456789abcdef";
    std::string hex;
    hex.reserve(thumb->size() * 2);
    for (const auto byte : *thumb) {
        const auto value = static_cast<unsigned char>(byte);
        hex.push_back(kDigits[value >> 4]);
        hex.push_back(kDigits[value & 0xF]);
    }
    co_await pool.query("INSERT INTO recipe_thumbnails (image_id, size, content) "
                        "VALUES ($1::uuid, $2, decode($3, 'hex')) "
                        "ON CONFLICT (image_id, size) DO NOTHING",
                        {std::string{iid}, std::to_string(thumb_size), hex});
    co_return recipe_image_data{.mime = "image/jpeg", .bytes = std::move(*thumb)};
}

// Same proven pieces the scrape flow runs; the route is a thin wrapper.
net::awaitable<recipe_image> fetch_recipe_image_to_space(db::pool& pool, store::store& storage,
                                                         const auth::user& actor,
                                                         std::string_view sid, std::string_view url,
                                                         const recipe_image_fetcher& fetch) {
    // Reachability is the scraper guard's call; a non-http link is never a
    // fetch at all.
    if (!url.starts_with("http://") && !url.starts_with("https://")) {
        throw http::http_error{http::status::bad_request, "Paste an http(s) image link"};
    }
    const std::string target{url};
    std::optional<fetched_recipe_image> fetched;
    if (fetch != nullptr) {
        fetched = co_await fetch(target);
    } else if (const auto real = co_await fetch_recipe_image(target); real.has_value()) {
        fetched =
            fetched_recipe_image{.mime = std::move(real->mime), .bytes = std::move(real->bytes)};
    }
    if (!fetched.has_value()) {
        throw http::http_error{http::status::bad_gateway, "Could not download the image",
                               "the link did not answer with an image"};
    }
    if (!usable_recipe_image(fetched->mime, store::as_bytes(std::string_view{fetched->bytes}))) {
        throw http::http_error{http::status::unprocessable_entity, "Not a usable image",
                               "the download is not a jpeg, png, webp, gif or avif"};
    }
    co_return co_await upload_recipe_image(pool, storage, actor, sid, fetched->mime,
                                           store::as_bytes(std::string_view{fetched->bytes}));
}

} // namespace ether::sync
