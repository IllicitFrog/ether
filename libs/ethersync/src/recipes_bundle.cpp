// Recipes bundle: streaming export and best-effort import of a whole
// recipes space. Format detection is marker-based, so the adapters stay
// independent: a manifest.json with format=ether-recipes is ours, recipe.json
// files are Recipya, .yaml files are Tandoor, remaining recipe JSON is
// Mealie. Everything funnels into one schema.org normalizer, so a foreign
// app is one field-mapper, and per-recipe failures never sink the batch.

#include "ether/sync/recipes_bundle.hpp"

#include "ether/sync/zip.hpp"

#include <ether/http/problem.hpp>
#include <ether/sync/repo.hpp>

#include <yaml-cpp/yaml.h>

#include <boost/json.hpp>
#include <boost/system.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <format>
#include <functional>
#include <map>
#include <set>

namespace ether::sync::recipes_bundle {

namespace http = ether::http;
namespace json = boost::json;
namespace net = boost::asio;

namespace {

constexpr int kFormatVersion = 1;
constexpr std::size_t kMaxEntries = 4000;
constexpr std::size_t kMaxImageBytes = 32 * 1024 * 1024;
constexpr int kMaxRecipes = 2000;

// ---- small shared helpers ----------------------------------------------------

// ISO-8601 durations (PT45M, PT1H30M, P0DT2H...) as whole minutes; nullopt
// when the text is not a duration we understand.
std::optional<int> iso_minutes(std::string_view text) {
    if (text.empty() || text.front() != 'P') {
        return std::nullopt;
    }
    int total = 0;
    std::size_t i = 1;
    bool in_time = false;
    while (i < text.size()) {
        // "PT..." — the date/time separator rides right after P with no
        // digits in front of it.
        if (text[i] == 'T' && !in_time) {
            in_time = true;
            ++i;
            continue;
        }
        std::size_t digits = 0;
        int value = 0;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
            value = value * 10 + (text[i] - '0');
            ++i;
            ++digits;
        }
        if (digits == 0 || i >= text.size()) {
            return std::nullopt;
        }
        const char unit = text[i++];
        if (unit == 'D' && !in_time) {
            total += value * 24 * 60;
        } else if (unit == 'H' && in_time) {
            total += value * 60;
        } else if (unit == 'M' && in_time) {
            total += value;
        } else if (unit == 'S' && in_time) {
            total += value > 0 ? 1 : 0;
        } else {
            return std::nullopt;
        }
    }
    return total;
}

std::optional<std::string> sniff_image_mime(std::span<const std::byte> bytes) {
    static constexpr std::array<std::byte, 4> kPng{std::byte{0x89}, std::byte{0x50},
                                                   std::byte{0x4E}, std::byte{0x47}};
    if (bytes.size() >= 12 && bytes[0] == std::byte{0x52} && bytes[1] == std::byte{0x49} &&
        bytes[8] == std::byte{0x57} && bytes[9] == std::byte{0x45}) {
        return std::string{"image/webp"};
    }
    if (bytes.size() >= 3 && bytes[0] == std::byte{0xFF} && bytes[1] == std::byte{0xD8}) {
        return std::string{"image/jpeg"};
    }
    if (bytes.size() >= 8 && std::equal(kPng.begin(), kPng.end(), bytes.begin())) {
        return std::string{"image/png"};
    }
    if (bytes.size() >= 4 && bytes[0] == std::byte{0x47} && bytes[1] == std::byte{0x49}) {
        return std::string{"image/gif"};
    }
    return std::nullopt;
}

std::string slugify(std::string_view title, int index) {
    std::string slug;
    bool dash = true;
    for (const char c : title) {
        if (std::isalnum(static_cast<unsigned char>(c)) != 0) {
            slug += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            dash = false;
        } else if (!dash && !slug.empty()) {
            slug += '-';
            dash = true;
        }
    }
    while (!slug.empty() && slug.back() == '-') {
        slug.pop_back();
    }
    if (slug.empty()) {
        slug = "recipe";
    }
    return std::format("{:04}-{}", index, slug);
}

// Imported keys arrive in dialects ("fatContent", "saturatedFats",
// "carbohydrates"): fold case, separators, a trailing s and the common
// aliases onto the app's canonical nutrient set (the scraper's labels) so
// one nutrient never lands as two rows. Unknown keys keep their readable
// Content-stripped label.
std::string nutrition_label(std::string_view key) {
    std::string out{key};
    if (out.size() > 7 && out.ends_with("Content")) {
        out.resize(out.size() - 7);
    }
    std::string fold;
    for (const char c : out) {
        if (std::isalnum(static_cast<unsigned char>(c)) != 0) {
            fold += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
    }
    if (!fold.empty() && fold.back() == 's') {
        fold.pop_back();
    }
    static constexpr std::pair<std::string_view, std::string_view> kCanonical[] = {
        {"calorie", "calories"},
        {"protein", "protein"},
        {"fat", "fat"},
        {"totalfat", "fat"},
        {"saturatedfat", "saturated fat"},
        {"unsaturatedfat", "unsaturated fat"},
        {"carb", "carbs"},
        {"carbohydrate", "carbs"},
        {"fiber", "fiber"},
        {"fibre", "fiber"},
        {"dietaryfiber", "fiber"},
        {"dietaryfibre", "fiber"},
        {"sugar", "sugar"},
        {"sodium", "sodium"},
        {"cholesterol", "cholesterol"},
        {"servingsize", "serving size"},
    };
    for (const auto& [from, to] : kCanonical) {
        if (fold == from) {
            return std::string{to};
        }
    }
    return out;
}

std::vector<std::string> string_list(const json::value& v) {
    std::vector<std::string> out;
    if (const auto* arr = v.if_array()) {
        for (const auto& item : *arr) {
            if (item.is_string()) {
                out.emplace_back(item.get_string().c_str());
            }
        }
    } else if (v.is_string()) {
        out.emplace_back(v.get_string().c_str());
    }
    return out;
}

std::vector<std::string> split_keywords(std::string_view joined) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (start <= joined.size()) {
        const std::size_t comma = joined.find(',', start);
        std::string_view part = joined.substr(
            start, comma == std::string_view::npos ? std::string_view::npos : comma - start);
        while (!part.empty() && part.front() == ' ') {
            part.remove_prefix(1);
        }
        while (!part.empty() && part.back() == ' ') {
            part.remove_suffix(1);
        }
        if (!part.empty()) {
            out.emplace_back(part);
        }
        if (comma == std::string_view::npos) {
            break;
        }
        start = comma + 1;
    }
    return out;
}

// ---- schema.org normalizer ---------------------------------------------------

// Server rule: 1..30 lowercase letters, digits, spaces, hyphens. Foreign
// exports carry Title Case and accents ("Crème Brûlée", "Ice Cream
// Flavor") — fold them into the rule instead of failing the recipe.
std::optional<std::string> sanitize_tag(std::string_view tag) {
    // Latin-1 accented letters (C3-prefixed UTF-8) plus the common long-vowel
    // letters of Latin Extended-A; anything else non-ASCII drops.
    static const std::map<std::string, char> kFolds = {
        {"\xc3\xa0", 'a'}, {"\xc3\xa1", 'a'}, {"\xc3\xa2", 'a'}, {"\xc3\xa4", 'a'},
        {"\xc3\xa3", 'a'}, {"\xc3\xa5", 'a'}, {"\xc3\xa8", 'e'}, {"\xc3\xa9", 'e'},
        {"\xc3\xaa", 'e'}, {"\xc3\xab", 'e'}, {"\xc3\xac", 'i'}, {"\xc3\xad", 'i'},
        {"\xc3\xae", 'i'}, {"\xc3\xaf", 'i'}, {"\xc3\xb2", 'o'}, {"\xc3\xb3", 'o'},
        {"\xc3\xb4", 'o'}, {"\xc3\xb6", 'o'}, {"\xc3\xb5", 'o'}, {"\xc3\xb9", 'u'},
        {"\xc3\xba", 'u'}, {"\xc3\xbb", 'u'}, {"\xc3\xbc", 'u'}, {"\xc3\xb1", 'n'},
        {"\xc3\xa7", 'c'}, {"\xc3\xbd", 'y'}, {"\xc3\x9f", 's'}, {"\xc4\x81", 'a'},
        {"\xc4\x93", 'e'}, {"\xc4\xab", 'i'}, {"\xc5\x8d", 'o'}, {"\xc5\xab", 'u'},
        {"\xc4\x8d", 'c'}, {"\xc5\xa1", 's'}, {"\xc5\xbe", 'z'}, {"\xc4\x87", 'c'},
        {"\xc5\x82", 'l'}, {"\xc5\x84", 'n'}, {"\xc5\x91", 'o'}, {"\xc5\xb1", 'u'},
        {"\xc4\x9f", 'g'},
    };
    std::string out;
    bool space = true;
    std::size_t i = 0;
    while (i < tag.size() && out.size() < 30) {
        const unsigned char c = static_cast<unsigned char>(tag[i]);
        if (c < 0x80) {
            const char lc = static_cast<char>(std::tolower(c));
            const bool ok =
                (std::isalnum(static_cast<unsigned char>(lc)) != 0) || lc == ' ' || lc == '-';
            if (ok && !(space && lc == ' ')) {
                out += lc;
                space = lc == ' ' || lc == '-';
            }
            ++i;
            continue;
        }
        bool folded = false;
        for (std::size_t len : {2uz, 3uz}) {
            if (i + len <= tag.size()) {
                if (const auto it = kFolds.find(std::string{tag.substr(i, len)});
                    it != kFolds.end()) {
                    out += it->second;
                    space = false;
                    folded = true;
                    i += len;
                    break;
                }
            }
        }
        if (!folded) {
            ++i;
        }
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '-')) {
        out.pop_back();
    }
    if (out.empty()) {
        return std::nullopt;
    }
    return out;
}

struct draft {
    recipe_input input;
    std::string title;                    // for the report, before validation
    std::vector<std::string> image_paths; // zip-relative, or http(s) pass-through
};

// Tags arrive Title-Cased or accented from every exporter; folding is the
// difference between a recipe importing and failing wholesale.
void add_tag(draft& d, std::string_view tag) {
    if (d.input.tags.size() >= 20) {
        return;
    }
    if (const auto clean = sanitize_tag(tag);
        clean.has_value() &&
        std::find(d.input.tags.begin(), d.input.tags.end(), *clean) == d.input.tags.end()) {
        d.input.tags.push_back(*clean);
    }
}

// recipya's url field holds an attribution for manual recipes ("Janine",
// "Unknown") — not a URL. Only real http(s) links survive.
std::string source_url_or_empty(std::string_view url) {
    return url.starts_with("http://") || url.starts_with("https://") ? std::string{url} : "";
}

// Pulls the schema.org slots the adapters (and ether's own round-trip) need.
// Fields other apps encode differently are mapped by the adapters first.
draft from_schema(const json::object& obj) {
    draft d;
    if (const auto* v = obj.if_contains("name"); v != nullptr && v->is_string()) {
        d.input.title = std::string{v->get_string().c_str()};
    }
    d.title = d.input.title;
    if (const auto* v = obj.if_contains("description"); v != nullptr && v->is_string()) {
        d.input.description = std::string{v->get_string().c_str()};
    }
    if (const auto* v = obj.if_contains("recipeIngredient")) {
        d.input.ingredients = string_list(*v);
    }
    if (const auto* v = obj.if_contains("recipeInstructions")) {
        if (const auto* arr = v->if_array()) {
            for (const auto& step : *arr) {
                if (step.is_string()) {
                    d.input.steps.emplace_back(step.get_string().c_str());
                } else if (const auto* s = step.if_object()) {
                    if (const auto* text = s->if_contains("text");
                        text != nullptr && text->is_string()) {
                        d.input.steps.emplace_back(text->get_string().c_str());
                    }
                }
            }
        } else if (v->is_string()) {
            d.input.steps.emplace_back(v->get_string().c_str());
        }
    }
    if (const auto* v = obj.if_contains("recipeYield")) {
        if (v->is_string()) {
            d.input.servings = std::string{v->get_string().c_str()};
        } else if (v->is_int64()) {
            d.input.servings = std::to_string(v->get_int64());
        }
    }
    for (const auto& [key, field] : std::array{std::pair{"prepTime", &d.input.prep_minutes},
                                               std::pair{"cookTime", &d.input.cook_minutes}}) {
        if (const auto* v = obj.if_contains(key); v != nullptr && v->is_string()) {
            if (const auto minutes = iso_minutes(v->get_string().c_str()); minutes.has_value()) {
                *field = minutes;
            }
        }
    }
    if (const auto* v = obj.if_contains("url"); v != nullptr && v->is_string()) {
        d.input.source_url = source_url_or_empty(v->get_string().c_str());
    }
    if (const auto* v = obj.if_contains("keywords"); v != nullptr && v->is_string()) {
        for (const auto& tag : split_keywords(v->get_string().c_str())) {
            add_tag(d, tag);
        }
    }
    for (const auto* key : {"recipeCategory", "recipeCuisine"}) {
        if (const auto* v = obj.if_contains(key); v != nullptr && v->is_string()) {
            add_tag(d, v->get_string().c_str());
        }
    }
    if (const auto* v = obj.if_contains("nutrition"); v != nullptr && v->is_object()) {
        for (const auto& [key, value] : v->get_object()) {
            // servingSize duplicates recipeYield; the create path maps
            // nutrition to display rows, so it has nothing to do there.
            if (key == "servingSize") {
                continue;
            }
            if (value.is_string() || value.is_int64()) {
                d.input.nutrition.emplace_back(nutrition_label(key),
                                               value.is_string()
                                                   ? std::string{value.get_string().c_str()}
                                                   : std::to_string(value.get_int64()));
            }
        }
    }
    if (const auto* v = obj.if_contains("image")) {
        if (v->is_string()) {
            d.image_paths.emplace_back(v->get_string().c_str());
        } else if (const auto* arr = v->if_array()) {
            for (const auto& item : *arr) {
                if (item.is_string()) {
                    d.image_paths.emplace_back(item.get_string().c_str());
                }
            }
        }
    }
    return d;
}

// ---- import core --------------------------------------------------------------

// The whole zip is buffered by the request body, so the reader's random
// fetches are just slices of one shared buffer.
net::awaitable<zip::reader> open_archive(std::shared_ptr<std::vector<std::byte>> bytes) {
    auto fetch = [bytes](std::uint64_t offset,
                         std::uint32_t length) -> net::awaitable<std::vector<std::byte>> {
        const std::size_t start = static_cast<std::size_t>(offset);
        const std::size_t end = std::min(start + static_cast<std::size_t>(length), bytes->size());
        if (start > bytes->size() || end < start) {
            throw http::http_error{http::status::bad_request, "Invalid archive"};
        }
        co_return std::vector<std::byte>(bytes->begin() + static_cast<std::ptrdiff_t>(start),
                                         bytes->begin() + static_cast<std::ptrdiff_t>(end));
    };
    auto parsed = co_await zip::reader::parse(std::move(fetch), bytes->size());
    if (!parsed.has_value()) {
        throw http::http_error{http::status::bad_request, "Invalid archive", parsed.error()};
    }
    if (parsed->entries().size() > kMaxEntries) {
        throw http::http_error{http::status::bad_request, "Archive too large", "too many entries"};
    }
    co_return std::move(*parsed);
}

// entry_data hands back an expected; a miss inside a bundle we already
// parsed is a truncated entry, not a route error.
net::awaitable<std::vector<std::byte>> entry_bytes(const zip::reader& zip, const zip::entry& e) {
    const auto data = co_await zip.entry_data(e);
    if (!data.has_value()) {
        throw http::http_error{http::status::bad_request, "Invalid archive", data.error()};
    }
    co_return std::move(*data);
}

json::object parse_json_object(std::span<const std::byte> bytes) {
    const std::string text{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
    boost::system::error_code ec;
    const json::value parsed = json::parse(text, ec);
    if (ec || !parsed.is_object()) {
        throw http::http_error{http::status::bad_request, "Invalid recipe", "bad JSON"};
    }
    return parsed.as_object();
}

class importer {
  public:
    importer(db::pool& pool, store::store& storage, const auth::user& actor, std::string_view sid)
        : pool_{pool}, storage_{storage}, actor_{actor}, sid_{sid} {}

    void note_existing(const std::vector<recipe>& recipes) {
        for (const auto& r : recipes) {
            existing_.insert(r.title);
        }
    }

    void fail(const std::string& title, std::string_view error) {
        report.failed.emplace_back(title.empty() ? "(untitled)" : title, std::string{error});
    }

    bool duplicate(const std::string& title) {
        if (existing_.contains(title)) {
            report.skipped.push_back(title);
            return true;
        }
        return false;
    }

    // Images resolve against the archive: uploaded, then carried as the
    // relative URL form the create path accepts. `dir` is a fallback prefix
    // when a reference is not already archive-relative.
    net::awaitable<std::vector<std::string>> resolve_images(const zip::reader& zip, const draft& d,
                                                            const std::string& dir) {
        std::vector<std::string> urls;
        for (const auto& path : d.image_paths) {
            if (urls.size() >= 8) {
                break;
            }
            if (path.rfind("http", 0) == 0) {
                urls.push_back(path);
                continue;
            }
            const std::string clean = zip::safe_name(path);
            const zip::entry* found = find_entry(zip, clean);
            if (found == nullptr && !dir.empty() && !clean.starts_with(dir + '/')) {
                found = find_entry(zip, dir + "/" + clean);
            }
            // Last resort: some exporters reference bare file names for
            // entries that live under a per-recipe folder.
            if (found == nullptr) {
                const std::size_t name_pos = clean.find_last_of('/');
                const std::string base =
                    name_pos == std::string::npos ? clean : clean.substr(name_pos + 1);
                for (const auto& e : zip.entries()) {
                    if (zip::safe_name(e.name).ends_with("/" + base) ||
                        zip::safe_name(e.name) == base) {
                        found = &e;
                        break;
                    }
                }
            }
            if (found == nullptr) {
                continue;
            }
            const auto data = co_await zip.entry_data(*found);
            if (!data.has_value() || data->empty() || data->size() > kMaxImageBytes) {
                continue;
            }
            const auto mime = sniff_image_mime(*data);
            if (!mime.has_value()) {
                continue;
            }
            const auto image =
                co_await upload_recipe_image(pool_, storage_, actor_, sid_, *mime, *data);
            ++report.images;
            urls.push_back("/api/v1/spaces/" + sid_ + "/recipe-images/" + image.id);
        }
        co_return urls;
    }

    // Returns false when skipped as a duplicate of an existing title.
    net::awaitable<bool> create(draft& d, std::vector<std::string> image_urls) {
        if (existing_.contains(d.input.title)) {
            report.skipped.push_back(d.input.title);
            co_return false;
        }
        existing_.insert(d.input.title);
        d.input.image_urls = std::move(image_urls);
        try {
            co_await create_recipe(pool_, actor_, sid_, std::move(d.input));
            ++report.imported;
            co_return true;
        } catch (const std::exception& err) {
            fail(d.title, err.what());
            co_return false;
        }
    }

    import_report report;

  private:
    const zip::entry* find_entry(const zip::reader& zip, const std::string& clean) const {
        for (const auto& e : zip.entries()) {
            if (zip::safe_name(e.name) == clean) {
                return &e;
            }
        }
        return nullptr;
    }

    db::pool& pool_;
    store::store& storage_;
    const auth::user& actor_;
    std::string sid_;
    std::set<std::string> existing_;
};

// ---- format adapters ----------------------------------------------------------

// Ether round-trip: manifest books carry recipe slug lists; books are
// recreated first, then each recipe files itself by its file-name slug.
net::awaitable<void> import_ether(db::pool& pool, const auth::user& actor, std::string_view sid,
                                  const zip::reader& zip, const json::object& manifest,
                                  importer& in) {
    std::map<std::string, std::string> slug_to_book; // recipe slug -> new book id
    if (const auto* books = manifest.if_contains("books"); books != nullptr && books->is_array()) {
        for (const auto& b : books->as_array()) {
            if (!b.is_object()) {
                continue;
            }
            const auto& obj = b.as_object();
            const auto* name = obj.if_contains("name");
            const auto* slugs = obj.if_contains("recipes");
            if (name == nullptr || !name->is_string() || slugs == nullptr || !slugs->is_array()) {
                continue;
            }
            const auto book = co_await create_recipe_book(pool, actor, sid,
                                                          std::string{name->get_string().c_str()});
            for (const auto& slug : slugs->as_array()) {
                if (slug.is_string()) {
                    slug_to_book.emplace(std::string{slug.get_string().c_str()}, book.id);
                }
            }
        }
    }

    for (const auto& e : zip.entries()) {
        if (!e.name.starts_with("recipes/") || !e.name.ends_with(".json")) {
            continue;
        }
        draft d;
        try {
            d = from_schema(parse_json_object(co_await entry_bytes(zip, e)));
        } catch (const std::exception& err) {
            in.fail(e.name, err.what());
            continue;
        }
        const std::string stem =
            e.name.substr(8, e.name.size() - 8 - 5); // "recipes/" head, ".json" tail
        if (const auto it = slug_to_book.find(stem); it != slug_to_book.end()) {
            d.input.book_ids.push_back(it->second);
        }
        if (in.duplicate(d.input.title)) {
            continue;
        }
        try {
            for (auto& url : co_await in.resolve_images(zip, d, "recipes/" + stem)) {
                d.input.image_urls.push_back(std::move(url));
            }
            co_await in.create(d, std::move(d.input.image_urls));
        } catch (const std::exception& err) {
            in.fail(d.title, err.what());
        }
    }
}

// Recipya: <title>/recipe.json plus the image file(s) beside it. The image
// field points at the old recipya server (unreachable), so it is ignored in
// favour of the sibling files.
net::awaitable<void> import_recipya(const zip::reader& zip, importer& in) {
    for (const auto& e : zip.entries()) {
        const std::string name = zip::safe_name(e.name);
        const std::size_t slash = name.rfind('/');
        if (name.substr(slash == std::string::npos ? 0 : slash + 1) != "recipe.json" ||
            slash == std::string::npos) {
            continue;
        }
        const std::string dir = name.substr(0, slash);
        draft d;
        try {
            d = from_schema(parse_json_object(co_await entry_bytes(zip, e)));
        } catch (const std::exception& err) {
            in.fail(name, err.what());
            continue;
        }
        // Duplicate titles are skipped before any image bytes flow — a
        // re-import must not churn orphaned image uploads.
        if (in.duplicate(d.input.title)) {
            continue;
        }
        d.image_paths.clear();
        try {
            for (const auto& sib : zip.entries()) {
                const std::string sname = zip::safe_name(sib.name);
                if (sname.size() <= dir.size() + 1 || !sname.starts_with(dir + '/') ||
                    sname.ends_with(".json") || d.image_paths.size() >= 8) {
                    continue;
                }
                d.image_paths.push_back(sname.substr(dir.size() + 1));
            }
            for (auto& url : co_await in.resolve_images(zip, d, dir)) {
                d.input.image_urls.push_back(std::move(url));
            }
            co_await in.create(d, std::move(d.input.image_urls));
        } catch (const std::exception& err) {
            in.fail(d.title, err.what());
        }
    }
}

// Mealie: <slug>.json files with a Mealie Recipe model, images under
// images/<slug>/. Ingredients ride the pre-rendered display strings.
std::vector<std::string> mealie_ingredients(const json::value& v) {
    std::vector<std::string> out;
    if (const auto* arr = v.if_array()) {
        for (const auto& item : *arr) {
            if (item.is_string()) {
                out.emplace_back(item.get_string().c_str());
            } else if (const auto* obj = item.if_object()) {
                if (const auto* display = obj->if_contains("display");
                    display != nullptr && display->is_string()) {
                    out.emplace_back(display->get_string().c_str());
                } else if (const auto* note = obj->if_contains("note");
                           note != nullptr && note->is_string()) {
                    out.emplace_back(note->get_string().c_str());
                }
            }
        }
    }
    return out;
}

net::awaitable<void> import_mealie(const zip::reader& zip, importer& in) {
    for (const auto& e : zip.entries()) {
        const std::string name = zip::safe_name(e.name);
        if (!name.ends_with(".json") || name.starts_with("images/") || name == "manifest.json") {
            continue;
        }
        const auto bytes = co_await entry_bytes(zip, e);
        json::object obj;
        try {
            obj = parse_json_object(bytes);
        } catch (const std::exception&) {
            continue;
        }
        if (obj.if_contains("recipeIngredient") == nullptr ||
            obj.if_contains("recipeInstructions") == nullptr) {
            continue;
        }
        auto d = from_schema(obj);
        if (d.input.ingredients.empty()) {
            d.input.ingredients = mealie_ingredients(obj.at("recipeIngredient"));
        }
        if (const auto* v = obj.if_contains("orgURL"); v != nullptr && v->is_string()) {
            d.input.source_url = source_url_or_empty(v->get_string().c_str());
        }
        for (const auto* key : {"tags", "categories"}) {
            if (const auto* v = obj.if_contains(key); v != nullptr && v->is_array()) {
                for (const auto& t : v->as_array()) {
                    if (t.is_string()) {
                        add_tag(d, t.get_string().c_str());
                    } else if (const auto* o = t.if_object()) {
                        if (const auto* n = o->if_contains("name");
                            n != nullptr && n->is_string()) {
                            add_tag(d, n->get_string().c_str());
                        }
                    }
                }
            }
        }
        if (const auto* v = obj.if_contains("nutrition"); v != nullptr && v->is_object()) {
            for (const auto& [key, value] : v->get_object()) {
                if ((value.is_string() || value.is_int64()) && d.input.nutrition.size() < 16) {
                    d.input.nutrition.emplace_back(nutrition_label(key),
                                                   value.is_string()
                                                       ? std::string{value.get_string().c_str()}
                                                       : std::to_string(value.get_int64()));
                }
            }
        }
        if (d.input.title.empty()) {
            continue;
        }
        const std::string slug = name.substr(0, name.size() - 5);
        if (in.duplicate(d.input.title)) {
            continue;
        }
        try {
            for (auto& url : co_await in.resolve_images(zip, d, "images/" + slug)) {
                d.input.image_urls.push_back(std::move(url));
            }
            co_await in.create(d, std::move(d.input.image_urls));
        } catch (const std::exception& err) {
            in.fail(d.title, err.what());
        }
    }
}

// Tandoor: YAML files; exported ingredients are flattened strings (nested
// maps render as "amount unit food"), steps carry instruction text.
std::string yaml_as_string(const YAML::Node& node) {
    if (node.IsScalar()) {
        return node.as<std::string>();
    }
    if (node.IsSequence()) {
        std::string out;
        for (const auto& item : node) {
            if (!out.empty()) {
                out += ", ";
            }
            out += yaml_as_string(item);
        }
        return out;
    }
    if (node.IsMap()) {
        std::string out;
        for (const auto& pair : node) {
            if (!out.empty()) {
                out += ' ';
            }
            out += yaml_as_string(pair.second);
        }
        return out;
    }
    return "";
}

draft from_tandoor(const YAML::Node& node) {
    draft d;
    if (const auto name = node["name"]; name && name.IsScalar()) {
        d.input.title = name.as<std::string>();
    }
    d.title = d.input.title;
    if (const auto v = node["description"]; v && v.IsScalar()) {
        d.input.description = v.as<std::string>();
    }
    if (const auto v = node["servings"]; v && v.IsScalar()) {
        d.input.servings = v.as<std::string>();
    }
    for (const auto& [key, field] : std::array{std::pair{"working_time", &d.input.prep_minutes},
                                               std::pair{"waiting_time", &d.input.cook_minutes}}) {
        if (const auto v = node[key]; v && v.IsScalar()) {
            try {
                *field = std::max(0, v.as<int>());
            } catch (const YAML::Exception&) {
            }
        }
    }
    if (const auto v = node["source_url"]; v && v.IsScalar()) {
        d.input.source_url = source_url_or_empty(v.as<std::string>());
    }
    if (const auto v = node["ingredients"]; v && v.IsSequence()) {
        for (const auto& item : v) {
            d.input.ingredients.push_back(yaml_as_string(item));
        }
    }
    if (const auto v = node["steps"]; v && v.IsSequence()) {
        for (const auto& item : v) {
            if (const auto text = item["instruction"]; text && text.IsScalar()) {
                d.input.steps.push_back(text.as<std::string>());
            } else if (item.IsScalar()) {
                d.input.steps.push_back(item.as<std::string>());
            }
        }
    }
    if (const auto v = node["tags"]; v && v.IsSequence()) {
        for (const auto& item : v) {
            if (item.IsScalar()) {
                add_tag(d, item.as<std::string>());
            } else if (const auto name = item["name"]; name && name.IsScalar()) {
                add_tag(d, name.as<std::string>());
            }
        }
    }
    if (const auto v = node["nutrition"]; v && v.IsMap()) {
        for (const auto& pair : v) {
            if (pair.first.IsScalar() && pair.second.IsScalar() &&
                pair.first.as<std::string>() != "servingSize") {
                d.input.nutrition.emplace_back(nutrition_label(pair.first.as<std::string>()),
                                               pair.second.as<std::string>());
            }
        }
    }
    if (const auto v = node["image"]; v && v.IsScalar()) {
        const std::string path = v.as<std::string>();
        if (!path.empty() && path != "no image") {
            d.image_paths.push_back(path);
        }
    }
    return d;
}

net::awaitable<void> import_tandoor(const zip::reader& zip, importer& in) {
    for (const auto& e : zip.entries()) {
        const std::string name = zip::safe_name(e.name);
        if (!name.ends_with(".yaml") && !name.ends_with(".yml")) {
            continue;
        }
        const auto bytes = co_await entry_bytes(zip, e);
        const std::string text{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
        YAML::Node doc;
        try {
            doc = YAML::Load(text);
        } catch (const YAML::Exception&) {
            continue;
        }
        auto d = from_tandoor(doc);
        if (d.input.title.empty()) {
            continue;
        }
        const std::size_t slash = name.find_last_of('/');
        const std::string dir = slash == std::string::npos ? "" : name.substr(0, slash);
        if (in.duplicate(d.input.title)) {
            continue;
        }
        try {
            for (auto& url : co_await in.resolve_images(zip, d, dir)) {
                d.input.image_urls.push_back(std::move(url));
            }
            co_await in.create(d, std::move(d.input.image_urls));
        } catch (const std::exception& err) {
            in.fail(d.title, err.what());
        }
    }
}

// ---- export ------------------------------------------------------------------

json::object recipe_to_schema(const recipe& r, const std::vector<std::string>& image_paths) {
    json::object out;
    out["@context"] = "https://schema.org";
    out["@type"] = "Recipe";
    out["name"] = r.title;
    if (!r.description.empty()) {
        out["description"] = r.description;
    }
    json::array ingredients;
    for (const auto& i : r.ingredients) {
        ingredients.emplace_back(i);
    }
    out["recipeIngredient"] = std::move(ingredients);
    json::array steps;
    for (const auto& s : r.steps) {
        steps.emplace_back(json::object{{"@type", "HowToStep"}, {"text", s}});
    }
    out["recipeInstructions"] = std::move(steps);
    if (!r.servings.empty()) {
        out["recipeYield"] = r.servings;
    }
    if (r.prep_minutes.has_value()) {
        out["prepTime"] = std::format("PT{}M", *r.prep_minutes);
    }
    if (r.cook_minutes.has_value()) {
        out["cookTime"] = std::format("PT{}M", *r.cook_minutes);
    }
    if (!r.source_url.empty()) {
        out["url"] = r.source_url;
    }
    if (!r.tags.empty()) {
        std::string keywords;
        for (const auto& t : r.tags) {
            if (!keywords.empty()) {
                keywords += ", ";
            }
            keywords += t;
        }
        out["keywords"] = keywords;
    }
    if (!r.nutrition.empty()) {
        json::object nutrition;
        for (const auto& [label, value] : r.nutrition) {
            nutrition[label] = value;
        }
        out["nutrition"] = std::move(nutrition);
    }
    json::array images;
    for (const auto& path : image_paths) {
        images.emplace_back(path);
    }
    if (!images.empty()) {
        out["image"] = std::move(images);
    }
    return out;
}

std::string image_extension(std::string_view mime) {
    if (mime == "image/webp")
        return ".webp";
    if (mime == "image/jpeg")
        return ".jpg";
    if (mime == "image/gif")
        return ".gif";
    return ".png";
}

// Streams the bundle: recipe JSON and images first, the manifest (which
// counts them) last, then the central directory.
class bundle_source : public http::body_source {
  public:
    bundle_source(std::vector<std::pair<std::string, std::string>> texts,
                  std::vector<std::pair<std::string, std::vector<std::byte>>> binaries,
                  std::string manifest_text)
        : texts_{std::move(texts)}, binaries_{std::move(binaries)},
          manifest_{std::move(manifest_text)} {}

    net::awaitable<std::optional<std::vector<std::byte>>> next() override {
        if (cursor_ < texts_.size()) {
            const auto& [name, text] = texts_[cursor_++];
            co_return writer_.add(name, std::string_view{text});
        }
        if (cursor_ - texts_.size() < binaries_.size()) {
            const auto& [name, bytes] = binaries_[cursor_++ - texts_.size()];
            co_return writer_.add(name, std::span<const std::byte>{bytes});
        }
        if (!manifest_sent_) {
            manifest_sent_ = true;
            co_return writer_.add("manifest.json", std::string_view{manifest_});
        }
        if (!finished_) {
            finished_ = true;
            auto tail = writer_.finish();
            if (!tail.empty()) {
                co_return std::optional{std::move(tail)};
            }
        }
        co_return std::nullopt;
    }

  private:
    std::vector<std::pair<std::string, std::string>> texts_;
    std::vector<std::pair<std::string, std::vector<std::byte>>> binaries_;
    std::string manifest_;
    std::size_t cursor_{0};
    bool manifest_sent_{false};
    bool finished_{false};
    zip::writer writer_;
};

} // namespace

// ---- entry points -------------------------------------------------------------

net::awaitable<import_report> import_zip(db::pool& pool, store::store& storage,
                                         const auth::user& actor, std::string_view sid,
                                         std::span<const std::byte> zip_bytes) {
    if (zip_bytes.empty()) {
        throw http::http_error{http::status::bad_request, "Invalid archive", "empty body"};
    }
    auto buffered = std::make_shared<std::vector<std::byte>>(zip_bytes.begin(), zip_bytes.end());
    const zip::reader zip = co_await open_archive(buffered);

    const zip::entry* manifest = nullptr;
    const zip::entry* recipya_json = nullptr;
    const zip::entry* tandoor_yaml = nullptr;
    for (const auto& e : zip.entries()) {
        const std::string name = zip::safe_name(e.name);
        if (name == "manifest.json") {
            manifest = &e;
        }
        if (const std::size_t slash = name.rfind('/');
            slash != std::string::npos && name.substr(slash + 1) == "recipe.json") {
            recipya_json = &e;
        }
        if (name.ends_with(".yaml") || name.ends_with(".yml")) {
            tandoor_yaml = &e;
        }
    }

    importer in{pool, storage, actor, sid};
    in.note_existing(co_await list_recipes(pool, actor, sid, "", "", "", kMaxRecipes));

    if (manifest != nullptr) {
        in.report.format = "ether";
        json::object manifest_obj;
        try {
            manifest_obj = parse_json_object(co_await entry_bytes(zip, *manifest));
        } catch (const std::exception&) {
            throw http::http_error{http::status::bad_request, "Invalid bundle",
                                   "manifest.json is corrupt"};
        }
        const auto* format = manifest_obj.if_contains("format");
        if (format == nullptr || !format->is_string() || format->get_string() != "ether-recipes") {
            throw http::http_error{http::status::bad_request, "Unrecognized bundle",
                                   "manifest.json is not an ether-recipes bundle"};
        }
        co_await import_ether(pool, actor, sid, zip, manifest_obj, in);
    } else if (recipya_json != nullptr) {
        in.report.format = "recipya";
        co_await import_recipya(zip, in);
    } else if (tandoor_yaml != nullptr) {
        in.report.format = "tandoor";
        co_await import_tandoor(zip, in);
    } else {
        in.report.format = "mealie";
        const auto done = static_cast<std::size_t>(in.report.imported) + in.report.skipped.size() +
                          in.report.failed.size();
        co_await import_mealie(zip, in);
        const auto total = static_cast<std::size_t>(in.report.imported) + in.report.skipped.size() +
                           in.report.failed.size();
        if (total == done) {
            throw http::http_error{http::status::bad_request, "Unrecognized bundle",
                                   "no recipes found in the archive"};
        }
    }
    co_return in.report;
}

net::awaitable<http::response> export_zip(db::pool& pool, store::store& storage,
                                          const auth::user& actor, std::string_view sid,
                                          std::string_view generator_version) {
    const auto recipes = co_await list_recipes(pool, actor, sid, "", "", "", kMaxRecipes);
    if (recipes.size() > kMaxRecipes) {
        throw http::http_error{http::status::bad_request, "Too many recipes",
                               "export supports up to 2000 recipes"};
    }
    const auto books = co_await list_recipe_books(pool, actor, sid);

    std::vector<std::pair<std::string, std::string>> texts;
    std::vector<std::pair<std::string, std::vector<std::byte>>> binaries;
    std::map<std::string, std::vector<std::string>> book_recipes; // book name -> slugs
    int index = 1;

    for (const auto& r : recipes) {
        const std::string slug = slugify(r.title, index++);
        std::vector<std::string> exported_images;
        int image_index = 1;
        for (const auto& url : r.image_urls) {
            const std::string marker = "/recipe-images/";
            const auto pos = url.find(marker);
            if (pos == std::string::npos) {
                continue; // remote links ride the JSON as-is
            }
            const std::string iid = url.substr(pos + marker.size());
            try {
                const auto content = co_await recipe_image_content(pool, storage, actor, sid, iid);
                const std::string name = "recipes/" + slug + "/image-" +
                                         std::to_string(image_index++) +
                                         image_extension(content.mime);
                exported_images.push_back(name);
                binaries.emplace_back(name, content.bytes);
            } catch (const std::exception& err) {
                spdlog::warn("recipes export: image {} skipped ({})", iid, err.what());
            }
        }
        texts.emplace_back("recipes/" + slug + ".json",
                           json::serialize(recipe_to_schema(r, exported_images)));
        for (const auto& bid : r.book_ids) {
            const auto it = std::find_if(books.begin(), books.end(),
                                         [&bid](const recipe_book& b) { return b.id == bid; });
            if (it != books.end()) {
                book_recipes[it->name].push_back(slug);
            }
        }
    }

    json::object manifest;
    manifest["format"] = "ether-recipes";
    manifest["version"] = kFormatVersion;
    manifest["generator"] = generator_version;
    manifest["count"] = static_cast<std::int64_t>(recipes.size());
    manifest["exported_at"] = std::format(
        "{:%FT%TZ}",
        std::chrono::time_point_cast<std::chrono::seconds>(std::chrono::system_clock::now()));
    if (!book_recipes.empty()) {
        json::array book_entries;
        for (const auto& [name, slugs] : book_recipes) {
            json::array slug_array;
            for (const auto& slug : slugs) {
                slug_array.emplace_back(slug);
            }
            book_entries.emplace_back(
                json::object{{"name", name}, {"recipes", std::move(slug_array)}});
        }
        manifest["books"] = std::move(book_entries);
    }

    http::response_base head{http::status::ok, 11};
    head.set(http::field::content_type, "application/zip");
    head.set(http::field::content_disposition,
             "attachment; filename=\"ether-recipes-" + std::string(sid.substr(0, 8)) + ".zip\"");
    co_return http::response::streamed(
        std::move(head), std::make_unique<bundle_source>(std::move(texts), std::move(binaries),
                                                         json::serialize(manifest)));
}

} // namespace ether::sync::recipes_bundle
