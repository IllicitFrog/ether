#pragma once

#include <boost/asio/awaitable.hpp>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <ether/audio/audio.hpp>
#include <ether/auth/sessions.hpp>
#include <ether/db/pool.hpp>
#include <ether/image/image.hpp>
#include <ether/store/store.hpp>

namespace ether::http {
class ws_hub;
}

namespace ether::sync {

namespace net = boost::asio;

struct space_info {
    std::string id;
    std::string name;
    std::string kind{"files"};
    std::int64_t retention_versions{10};
    std::int64_t seq{0};
    std::string created_at;
    bool notify{false}; // space notifications are off unless enabled
    // Names of groups the whole space is granted to: the sidebar files a
    // space under its groups instead of the owner's own list.
    std::vector<std::string> groups;
};

struct node_info {
    std::string id;
    std::string space_id;
    std::optional<std::string> parent_id;
    std::string name;
    bool is_dir{false};
    std::optional<std::string> current_version_id;
    std::int64_t size{0};
    bool trashed{false};
    std::string created_at; // upload/creation timestamp for sort UIs
};

struct manifest_chunk {
    std::string hash_hex;
    std::uint64_t size{0};
    std::uint64_t offset{0};
};

struct commit_request {
    std::optional<std::string> node_id;   // existing file node, or
    std::optional<std::string> parent_id; // ...create under this parent
    std::string name;                     // name for creation
    std::vector<manifest_chunk> chunks;
    std::uint64_t size{0};
    std::optional<std::string> base_version; // optimistic concurrency
};

struct commit_result {
    node_info node;
    std::string version_id;
    bool conflict_copied{false};
};

struct version_info {
    std::string id;
    std::int64_t size{0};
    std::string created_at;
};

struct journal_entry {
    std::int64_t seq{0};
    std::string node_id;
    std::string kind;
    std::string name;
    std::optional<std::string> parent_id;
    std::optional<std::string> version_id;
    bool is_dir{false};
    std::int64_t size{0};
    std::string ts;
};

// Domain operations. Authorization failures, missing entities, name clashes
// and quota breaches throw ether::http::http_error for problem+json rendering.

net::awaitable<space_info> create_space(db::pool& pool, const auth::user& actor,
                                        std::string_view name, std::string_view kind = "files");
net::awaitable<std::vector<space_info>> list_spaces(db::pool& pool, const auth::user& actor);
// Rewrites the caller's space order wholesale; ids must list every live space.
net::awaitable<void> reorder_spaces(db::pool& pool, const auth::user& actor,
                                    const std::vector<std::string>& ids);
net::awaitable<space_info> rename_space(db::pool& pool, const auth::user& actor,
                                        std::string_view sid, std::string_view name);
net::awaitable<space_info> get_space(db::pool& pool, const auth::user& actor, std::string_view sid);

// ---- soft-deleted spaces & instance settings ----------------------------------

// A deleted space owned by the caller, with the days of grace remaining.
struct deleted_space {
    std::string id;
    std::string name;
    std::string kind;
    std::string deleted_at;
    int days_left{0};
};

struct instance_settings {
    int space_grace_days{30};
    int user_grace_days{30};
    int trash_grace_days{30};                // 0 = keep trashed nodes until deleted manually
    std::string registration_mode{"public"}; // "public" | "approval"
    int feed_poll_minutes{30};               // how often the feed loop offers feeds a fetch
    std::string mb_contact;                  // contact riding the MusicBrainz UA (their policy)
    int session_ttl_days{7};                 // login window and sliding extension amount
    bool session_sliding{false};             // extend expiry on use (near-eternal for active tools)
};

net::awaitable<instance_settings> read_settings(db::pool& pool);
net::awaitable<void> write_space_grace_days(db::pool& pool, int days);
net::awaitable<void> write_user_grace_days(db::pool& pool, int days);
net::awaitable<void> write_trash_grace_days(db::pool& pool, int days);
net::awaitable<void> write_registration_mode(db::pool& pool, std::string_view mode);
net::awaitable<void> write_mb_contact(db::pool& pool, std::string_view contact);
net::awaitable<void> write_feed_poll_minutes(db::pool& pool, int minutes);
net::awaitable<void> write_session_ttl_days(db::pool& pool, int days);
net::awaitable<void> write_session_sliding(db::pool& pool, bool sliding);

// Owner-only soft delete: hides the space until restored or purged.
net::awaitable<void> soft_delete_space(db::pool& pool, const auth::user& actor,
                                       std::string_view sid);
// Owner-only force delete: permanently drops an already soft-deleted space
// and its content, skipping the rest of the grace window.
net::awaitable<void> hard_delete_space(db::pool& pool, store::store& storage,
                                       const auth::user& actor, std::string_view sid);
// Owner-only restore while inside the grace window.
net::awaitable<void> restore_space(db::pool& pool, const auth::user& actor, std::string_view sid);
// The caller's deleted spaces still inside the grace window.
net::awaitable<std::vector<deleted_space>> list_deleted_spaces(db::pool& pool,
                                                               const auth::user& actor);
// Hard-deletes spaces past their grace window; returns how many were purged.
// Callers should run chunk GC afterwards — gc() reconciles chunk refcounts
// against the reference tables, so cascaded refs are reclaimed there.
net::awaitable<std::int64_t> purge_expired_spaces(db::pool& pool);
net::awaitable<std::int64_t> purge_expired_users(db::pool& pool);
// Hard-deletes trashed nodes past trash_grace_days (0 keeps them forever).
net::awaitable<std::int64_t> purge_expired_trash(db::pool& pool);
net::awaitable<std::int64_t> purge_expired_notifications(db::pool& pool);

net::awaitable<node_info> mkdir(db::pool& pool, const auth::user& actor, std::string_view sid,
                                const std::optional<std::string>& parent_id, std::string_view name);
net::awaitable<node_info> get_node(db::pool& pool, const auth::user& actor, std::string_view nid);
net::awaitable<std::vector<node_info>> list_children(db::pool& pool, const auth::user& actor,
                                                     std::string_view sid,
                                                     const std::optional<std::string>& parent_id,
                                                     bool trashed_only);
net::awaitable<node_info> rename_node(db::pool& pool, const auth::user& actor, std::string_view nid,
                                      std::string_view new_name);
net::awaitable<node_info> move_node(db::pool& pool, const auth::user& actor, std::string_view nid,
                                    const std::optional<std::string>& new_parent_id);
net::awaitable<node_info> trash_node(db::pool& pool, const auth::user& actor, std::string_view nid);
net::awaitable<node_info> restore_node(db::pool& pool, const auth::user& actor,
                                       std::string_view nid);
// Permanently drops an already-trashed node and its subtree right now.
// run_gc=false defers the chunk gc to the caller — bulk loops run it once.
net::awaitable<void> hard_delete_node(db::pool& pool, store::store& storage,
                                      const auth::user& actor, std::string_view nid,
                                      bool run_gc = true);

// Universal trash: trashed nodes across all of the caller's spaces.
struct trash_entry {
    node_info node;
    std::string space_name;
    std::int64_t days_left{-1}; // -1 = trash retention disabled
};
net::awaitable<std::vector<trash_entry>> list_trash(db::pool& pool, const auth::user& actor);

// Bulk trash operations: each id runs the same per-item checks as its single
// form, and a failure is collected instead of aborting the rest — the reply
// reports what happened per id.
struct bulk_trash_result {
    struct failure {
        std::string id;
        std::string reason;
    };
    int ok{0};
    std::vector<failure> failed;
};
net::awaitable<bulk_trash_result> restore_trashed_bulk(db::pool& pool, const auth::user& actor,
                                                       const std::vector<std::string>& ids);
net::awaitable<bulk_trash_result> purge_trashed_bulk(db::pool& pool, store::store& storage,
                                                     const auth::user& actor,
                                                     const std::vector<std::string>& ids);

net::awaitable<commit_result> commit(db::pool& pool, const auth::user& actor, std::string_view sid,
                                     const commit_request& request);
net::awaitable<std::vector<version_info>> list_versions(db::pool& pool, const auth::user& actor,
                                                        std::string_view nid);
net::awaitable<std::vector<std::byte>> node_content(db::pool& pool, store::store& storage,
                                                    const auth::user& actor, std::string_view nid);
// Same bytes for an already-fetched (and access-checked) node.
net::awaitable<std::vector<std::byte>> content_of(db::pool& pool, store::store& storage,
                                                  const node_info& node);
// Assembly-ordered chunk hashes, for streaming responses.
net::awaitable<std::vector<std::string>> content_hashes(db::pool& pool, const node_info& node);

net::awaitable<std::vector<journal_entry>> pull_changes(db::pool& pool, const auth::user& actor,
                                                        std::string_view sid, std::int64_t cursor,
                                                        std::int64_t limit);

// Drops versions beyond each space's retention policy (current version is
// always kept) and garbage-collects unreferenced chunks. Returns versions removed.
net::awaitable<std::uint64_t> enforce_retention_all(db::pool& pool, store::store& storage);

struct share_info {
    std::string id;
    std::string node_id;
    std::string perms;
    bool has_password{false};
    std::optional<std::string> expires_at;
    std::string created_at;
    std::string link_token; // only populated at creation, never stored raw
};

struct share_view {
    share_info share;
    node_info node;
    bool locked{false}; // password required
};

// Public links are read-only; anyone who can open the node may publish one.
net::awaitable<share_info> create_share(db::pool& pool, const auth::user& actor,
                                        std::string_view nid, std::string_view perms,
                                        std::optional<std::chrono::seconds> ttl,
                                        const std::optional<std::string>& password);
net::awaitable<std::vector<share_info>> list_shares(db::pool& pool, const auth::user& actor,
                                                    std::string_view nid);
net::awaitable<void> revoke_share(db::pool& pool, const auth::user& actor, std::string_view id);
// Throws 404 unknown, 410 expired.
net::awaitable<share_view> resolve_share(db::pool& pool, std::string_view token,
                                         const std::optional<std::string>& password = std::nullopt);
// Throws 403 on wrong password.
net::awaitable<share_view> unlock_share(db::pool& pool, std::string_view token,
                                        std::string_view password);
// Browses inside a share subtree; password needed when the share has one.
net::awaitable<std::vector<node_info>> share_children(db::pool& pool, std::string_view token,
                                                      const std::optional<std::string>& parent_id,
                                                      const std::optional<std::string>& password);
net::awaitable<node_info> share_node(db::pool& pool, std::string_view token, std::string_view nid,
                                     const std::optional<std::string>& password);
net::awaitable<std::vector<node_info>> search_nodes(db::pool& pool, const auth::user& actor,
                                                    std::string_view sid, std::string_view query);

// One fuzzy hit plus the space it lives in, for the global search page.
struct search_hit {
    node_info node;
    std::string space_name;
    std::string space_kind;
};

// Fuzzy name search across every space the actor can see (owned + granted).
net::awaitable<std::vector<search_hit>> search_all_nodes(db::pool& pool, const auth::user& actor,
                                                         std::string_view query);

// ---- generic thumbnail cache --------------------------------------------------

net::awaitable<std::optional<std::vector<std::byte>>>
cached_thumbnail(db::pool& pool, std::string_view version_id, int size);
net::awaitable<void> store_thumbnail(db::pool& pool, std::string_view version_id, int size,
                                     std::span<const std::byte> jpeg);

// ---- native space kinds -------------------------------------------------------

// Native kinds shipped by etherd — the closed set known_space_kind accepts:
// files, gallery, board, calendar, recipe, office, contacts, notes, rss, diagrams, audio.
bool known_space_kind(std::string_view kind);

// Message board: threads are posts with no parent; replies reference one.
// Bodies are rich text (HTML from the WYSIWYG editor; sanitized at render).
struct board_post {
    std::string id;
    std::optional<std::string> parent_id;
    std::string author;
    std::string title;
    std::string body;
    std::optional<std::string> cover_node_id;
    std::string created_at;
    std::optional<std::string> edited_at;
    std::optional<std::string> pinned_at;   // threads only; set by the owner
    std::optional<std::string> category_id; // threads only; nullopt = General
    std::optional<std::string> locked_at;   // threads only; a lock freezes replies
    bool can_delete{false};
    bool can_edit{false}; // the author only — not even the owner may rewrite
    bool can_pin{false};  // the space owner or admin
    bool can_lock{false}; // the space owner, admin, or the thread's author
    bool can_move{false}; // recategorize: the space owner or admin
};

// Two-level categories per board space: a sub-category carries its parent and
// can never be a parent itself. thread_count covers threads filed directly.
struct board_category {
    std::string id;
    std::optional<std::string> parent_id;
    std::string name;
    int position{0};
    int thread_count{0};
};

net::awaitable<std::vector<board_post>> list_posts(db::pool& pool, const auth::user& actor,
                                                   std::string_view sid);
net::awaitable<board_post>
create_post(db::pool& pool, const auth::user& actor, std::string_view sid, std::string_view title,
            std::string_view body, const std::optional<std::string>& parent_id,
            const std::optional<std::string>& cover_node_id = std::nullopt,
            const std::optional<std::string>& category_id = std::nullopt);
// The author may re-edit the body; created_at stays, edited_at is stamped.
net::awaitable<board_post> update_post(db::pool& pool, const auth::user& actor,
                                       std::string_view sid, std::string_view pid,
                                       std::string_view body);
// Author, space owner or admin may delete; replies cascade with their thread.
net::awaitable<void> delete_post(db::pool& pool, const auth::user& actor, std::string_view sid,
                                 std::string_view pid);
// Pinning is the board owner's privilege: pinned threads float to the top
// (both here and in the web's own sort). Replies cannot be pinned.
net::awaitable<board_post> pin_post(db::pool& pool, const auth::user& actor, std::string_view sid,
                                    std::string_view pid, bool pinned);
// Locking a thread freezes discussion: no new replies from anyone (the
// locker included) while authors keep editing their own posts. The thread's
// author, the board owner, or an admin may lock and unlock.
net::awaitable<board_post> lock_post(db::pool& pool, const auth::user& actor, std::string_view sid,
                                     std::string_view pid, bool locked);
// Recategorize a thread (nullopt = back to General); owner or admin only.
net::awaitable<board_post> set_post_category(db::pool& pool, const auth::user& actor,
                                             std::string_view sid, std::string_view pid,
                                             const std::optional<std::string>& category_id);

net::awaitable<std::vector<board_category>> list_categories(db::pool& pool, const auth::user& actor,
                                                            std::string_view sid);
// Only the board owner or an admin manages categories; parent_id empty means
// a top-level category, otherwise it must name a top-level category of the
// same space (two levels, never deeper).
net::awaitable<board_category> create_category(db::pool& pool, const auth::user& actor,
                                               std::string_view sid, std::string_view name,
                                               const std::optional<std::string>& parent_id);
net::awaitable<board_category> rename_category(db::pool& pool, const auth::user& actor,
                                               std::string_view sid, std::string_view cid,
                                               std::string_view name);
// The uncategorized tab's display name (default 'General') — a label, not a
// category row; the threads themselves carry no category.
net::awaitable<std::string> general_label(db::pool& pool, std::string_view sid);
net::awaitable<std::string> rename_general_label(db::pool& pool, const auth::user& actor,
                                                 std::string_view sid, std::string_view name);
net::awaitable<void> delete_category(db::pool& pool, const auth::user& actor, std::string_view sid,
                                     std::string_view cid);

// ---- notes spaces -------------------------------------------------------------

// Flat note cards (title + plain-text body), Keep-style: pinned cards float
// to the top. The space's discussion area rides board_posts and its routes,
// so this struct is only the cards themselves.
struct note_line {
    std::string text;
    std::string author;
};

struct note {
    std::string id;
    std::string author; // who created the card — never changes
    std::string title;
    std::vector<note_line> lines;
    std::string created_at;
    std::string updated_at;
    std::optional<std::string> edited_by; // last hand on the card, when any
    bool pinned{false};
    bool can_delete{false}; // any editor maintains the space
    bool can_edit{false};   // any editor: shared spaces are collaborative
    bool can_pin{false};    // the space owner or admin
};

net::awaitable<std::vector<note>> list_notes(db::pool& pool, const auth::user& actor,
                                             std::string_view sid);
// `body` is the plain newline-joined text; the server diffs it against the
// stored lines so every kept line keeps its author and new lines land on the
// editor.
net::awaitable<note> create_note(db::pool& pool, const auth::user& actor, std::string_view sid,
                                 std::string_view title, std::string_view body);
net::awaitable<note> update_note(db::pool& pool, const auth::user& actor, std::string_view sid,
                                 std::string_view nid, std::string_view title,
                                 std::string_view body);
net::awaitable<void> delete_note(db::pool& pool, const auth::user& actor, std::string_view sid,
                                 std::string_view nid);
// Pin or unpin a card; the space owner or admin only, like board pins.
net::awaitable<note> pin_note(db::pool& pool, const auth::user& actor, std::string_view sid,
                              std::string_view nid, bool pinned);

// ---- calendar spaces ----------------------------------------------------------

struct calendar_event {
    std::string id;
    std::string title;
    std::string description;
    std::string starts_at;
    std::optional<std::string> ends_at;
    bool all_day{false};
    std::string author;
    std::string created_at;
    bool can_delete{false};
};

struct calendar_poll_option {
    std::string id;
    std::string date;
    std::vector<std::string> voters;
};

struct calendar_poll {
    std::string id;
    std::string question;
    std::string author;
    std::string created_at;
    bool closed{false};
    bool can_delete{false};
    std::vector<calendar_poll_option> options;
};

net::awaitable<std::vector<calendar_event>> list_events(db::pool& pool, const auth::user& actor,
                                                        std::string_view sid);
net::awaitable<calendar_event>
create_event(db::pool& pool, const auth::user& actor, std::string_view sid, std::string_view title,
             std::string_view description, std::string_view starts_at,
             const std::optional<std::string>& ends_at, bool all_day);
net::awaitable<void> delete_event(db::pool& pool, const auth::user& actor, std::string_view sid,
                                  std::string_view eid);
net::awaitable<std::vector<calendar_poll>> list_polls(db::pool& pool, const auth::user& actor,
                                                      std::string_view sid);
net::awaitable<calendar_poll> create_poll(db::pool& pool, const auth::user& actor,
                                          std::string_view sid, std::string_view question,
                                          const std::vector<std::string>& dates);
net::awaitable<void> delete_poll(db::pool& pool, const auth::user& actor, std::string_view sid,
                                 std::string_view pid);
net::awaitable<void> set_poll_votes(db::pool& pool, const auth::user& actor, std::string_view sid,
                                    std::string_view pid,
                                    const std::vector<std::string>& option_ids);
net::awaitable<void> set_poll_closed(db::pool& pool, const auth::user& actor, std::string_view sid,
                                     std::string_view pid, bool closed);

// ---- recipe book spaces --------------------------------------------------------

struct recipe {
    std::string id;
    std::vector<std::string> book_ids; // books this recipe is filed in
    std::string title;
    std::string description;
    std::vector<std::string> ingredients;
    std::vector<std::string> steps;
    std::vector<std::string> tags;
    std::string servings;
    std::optional<int> prep_minutes;
    std::optional<int> cook_minutes;
    std::string source_url;
    std::vector<std::string> image_urls; // first is the thumbnail
    std::vector<std::pair<std::string, std::string>> nutrition;
    std::string author;
    std::string created_at;
    bool can_delete{false};
    bool can_edit{false};
};

struct recipe_input {
    std::vector<std::string> book_ids;
    std::string title;
    std::string description;
    std::vector<std::string> ingredients;
    std::vector<std::string> steps;
    std::vector<std::string> tags;
    std::string servings;
    std::optional<int> prep_minutes;
    std::optional<int> cook_minutes;
    std::string source_url;
    std::vector<std::string> image_urls;
    std::vector<std::pair<std::string, std::string>> nutrition;
};

// One row per distinct tag in a space, with how many recipes carry it.
struct tag_usage {
    std::string tag;
    std::int64_t recipes{0};
};

struct recipe_book {
    std::string id;
    std::string name;
    std::int64_t recipes{0};
};

// An uploaded recipe picture; bytes are held by the chunk store.
struct recipe_image {
    std::string id;
    std::string mime;
    std::int64_t size{0};
};

struct recipe_image_data {
    std::string mime;
    std::vector<std::byte> bytes;
};

// `book` is "all", "none" (unfiled) or a book id; empty `q`/`tag` skip filters.
// The list route caps at 500; bundle export/import must see every recipe.
net::awaitable<std::vector<recipe>> list_recipes(db::pool& pool, const auth::user& actor,
                                                 std::string_view sid, std::string_view q,
                                                 std::string_view tag, std::string_view book,
                                                 std::int64_t limit);
net::awaitable<recipe> create_recipe(db::pool& pool, const auth::user& actor, std::string_view sid,
                                     recipe_input input);
net::awaitable<recipe> get_recipe(db::pool& pool, const auth::user& actor, std::string_view sid,
                                  std::string_view rid);
// Full replace; rewrites book membership wholesale.
net::awaitable<recipe> update_recipe(db::pool& pool, store::store& storage, const auth::user& actor,
                                     std::string_view sid, std::string_view rid,
                                     recipe_input input);
net::awaitable<void> delete_recipe(db::pool& pool, store::store& storage, const auth::user& actor,
                                   std::string_view sid, std::string_view rid);
net::awaitable<std::vector<recipe_book>> list_recipe_books(db::pool& pool, const auth::user& actor,
                                                           std::string_view sid);
net::awaitable<recipe_book> create_recipe_book(db::pool& pool, const auth::user& actor,
                                               std::string_view sid, std::string_view name);
net::awaitable<void> delete_recipe_book(db::pool& pool, const auth::user& actor,
                                        std::string_view sid, std::string_view bid);
net::awaitable<recipe_image> upload_recipe_image(db::pool& pool, store::store& storage,
                                                 const auth::user& actor, std::string_view sid,
                                                 std::string_view mime,
                                                 std::span<const std::byte> bytes);

// A downloaded picture for paste-a-link (binary-safe bytes plus content type).
struct fetched_recipe_image {
    std::string mime;
    std::string bytes;
};

// Injectable so tests never touch the network; empty means the scraper's
// public-host-guarded fetch (the same one the scrape flow uses).
using recipe_image_fetcher =
    std::function<net::awaitable<std::optional<fetched_recipe_image>>(const std::string& url)>;

// Paste-a-link: download through the scraper's public-host guard, validate a
// real decodable image, store like an upload — hotlinks rot, recipes don't.
net::awaitable<recipe_image> fetch_recipe_image_to_space(db::pool& pool, store::store& storage,
                                                         const auth::user& actor,
                                                         std::string_view sid, std::string_view url,
                                                         const recipe_image_fetcher& fetch = {});
net::awaitable<recipe_image_data> recipe_image_content(db::pool& pool, store::store& storage,
                                                       const auth::user& actor,
                                                       std::string_view sid, std::string_view iid);
// Cached JPEG re-encode (256 or 1024 on the long edge), generated on first
// request and stored beside the image row.
net::awaitable<recipe_image_data> recipe_image_thumb(db::pool& pool, store::store& storage,
                                                     const auth::user& actor, std::string_view sid,
                                                     std::string_view iid, int size);
net::awaitable<std::vector<tag_usage>> list_recipe_tags(db::pool& pool, const auth::user& actor,
                                                        std::string_view sid);
// Renaming onto an existing tag merges them. Returns affected recipe count.
net::awaitable<std::int64_t> rename_recipe_tag(db::pool& pool, const auth::user& actor,
                                               std::string_view sid, std::string_view from,
                                               std::string_view to);
net::awaitable<std::int64_t> delete_recipe_tag(db::pool& pool, const auth::user& actor,
                                               std::string_view sid, std::string_view tag);

// ---- contacts spaces ------------------------------------------------------------

// The account a contact links to: a local user (domain empty, bare-username handle) or a
// befriended remote shadow (handle user@domain, visible only to whoever befriended it).
struct linked_account {
    std::string id;
    std::string username;
    std::string domain;
    std::string handle;
    std::string presence; // online/away/'' — local accounts only ever report
};

struct contact {
    std::string id;
    std::string name;
    std::string organization;
    std::vector<std::string> emails;
    std::vector<std::string> phones;
    std::string address;
    std::string birthday;
    std::string notes;
    std::optional<linked_account> linked;
    std::string author;
    std::string created_at;
    bool can_delete{false};
    bool can_edit{false};
};

struct contact_input {
    std::string name;
    std::string organization;
    std::vector<std::string> emails;
    std::vector<std::string> phones;
    std::string address;
    std::string birthday;
    std::string notes;
    std::optional<std::string> linked_user_id; // nullopt = unlinked
};

// `q` filters across name, organization and emails; empty skips the filter.
net::awaitable<std::vector<contact>> list_contacts(db::pool& pool, const auth::user& actor,
                                                   std::string_view sid, std::string_view q);
net::awaitable<contact> create_contact(db::pool& pool, const auth::user& actor,
                                       std::string_view sid, contact_input input);
net::awaitable<contact> get_contact(db::pool& pool, const auth::user& actor, std::string_view sid,
                                    std::string_view cid);
// Full replace; unlinking is an input with no linked_user_id.
net::awaitable<contact> update_contact(db::pool& pool, const auth::user& actor,
                                       std::string_view sid, std::string_view cid,
                                       contact_input input);
net::awaitable<void> delete_contact(db::pool& pool, const auth::user& actor, std::string_view sid,
                                    std::string_view cid);

// ---- private messages, blocks, notifications ------------------------------------

struct conversation_member_summary {
    std::string user_id;
    std::string username;
    std::string read_at;    // '' when the member never read
    std::string presence;   // 'online' | 'away' | '' (offline)
    bool call_ready{false}; // a call-capable client (tray, phone) is live
};

// SQL computing 'online' (active within 2 min) / 'away' (within 30 min) / ''
// from the freshest live session of the user identified by user_expr.
std::string presence_sql(const std::string& user_expr);

struct conversation_summary {
    std::string id;
    std::string kind; // "dm" | "group"
    std::string title;
    std::string last_at;
    std::int64_t unread{0};
    // Membership changed since the last era write: a session holding the
    // newest era key should rotate (a departed member kept that key).
    bool keys_stale{false};
    std::vector<conversation_member_summary> members;
};

struct message_row {
    std::string id;
    std::string sender_id;
    std::string sender_username;
    std::string body; // opaque ciphertext once encrypted; iv=="" marks legacy
    std::string iv;
    std::string created_at;
    int key_generation{0}; // key era the body is sealed under
    // Attached file, when the message carries one. The bytes stay
    // server-side; iv travels to the client so readers can decrypt.
    std::string attachment_id;
    std::string attachment_name;
    std::string attachment_mime;
    std::int64_t attachment_size{0};
    std::string attachment_iv;
    // Key era the attachment bytes were sealed under; nullopt on legacy rows
    // uploaded before eras were recorded (those stay sendable in any era).
    std::optional<int> attachment_key_generation;
    bool has_attachment() const { return !attachment_id.empty(); }
};

// End-to-end-encrypted chat: one ECDH identity per user, conversation keys
// wrapped per member, everything server-side is opaque blobs.
struct chat_identity {
    std::string public_key; // base64 SPKI
    std::string blob;       // private key sealed under the vault key (vault-required)
    std::string iv;
};

struct member_key {
    std::string user_id;
    std::string username;
    std::string public_key;
};

struct key_bag {
    std::string user_id;    // wrapped for
    std::string wrapped_by; // sealed by
    // The wrapper's current public key: unwrapping must not depend on the
    // wrapper still being a member — leavers' wraps stay behind.
    std::string wrapped_by_key;
    std::string blob;
    std::string iv;
    int generation{0}; // key era the wrap belongs to
};

struct block_entry {
    std::string user_id;
    std::string username;
    std::string domain;
    std::string handle; // username locally, user@domain for federated
    std::string created_at;
};

struct notification_row {
    std::string id;
    std::string kind;
    std::string title;
    std::string body;
    std::string link;
    bool unread{false};
    std::string created_at;
};

net::awaitable<bool> is_blocked(db::pool& pool, std::string_view a, std::string_view b);

net::awaitable<std::vector<conversation_summary>>
list_conversations(db::pool& pool, const auth::user& actor,
                   const std::optional<std::string>& only_id = std::nullopt);
// my_domain (empty = federation off) gates the outbox emission: every
// federated mutation rides the replication channel to the peer.
net::awaitable<conversation_summary> create_conversation(db::pool& pool, const auth::user& actor,
                                                         const std::vector<std::string>& member_ids,
                                                         std::string_view title, bool* existing,
                                                         std::string_view my_domain = "");
// The conversation's newest 500 messages, ascending (clients read history that
// way); `before` pages further back — only messages older than it are returned.
net::awaitable<std::vector<message_row>>
list_messages(db::pool& pool, const auth::user& actor, std::string_view cid,
              const std::optional<std::string>& before = std::nullopt);
net::awaitable<message_row>
send_message(db::pool& pool, const auth::user& actor, std::string_view cid, std::string_view blob,
             std::string_view iv, std::optional<int> key_generation = std::nullopt,
             std::string_view my_domain = "", std::string_view attachment_id = "");

// Chat attachments: client-encrypted blobs stored opaquely, one per message; the
// send claims the row, refusing claims the sealing era could never decrypt.
net::awaitable<std::string> send_chat_attachment(db::pool& pool, const auth::user& actor,
                                                 std::string_view cid, std::string_view name,
                                                 std::string_view mime, std::string_view iv,
                                                 std::string_view data,
                                                 std::optional<int> key_generation = std::nullopt);
struct chat_attachment_data {
    std::string conversation_id;
    std::string name;
    std::string mime;
    std::string iv;
    std::string data;
};
net::awaitable<chat_attachment_data> get_chat_attachment(db::pool& pool, const auth::user& actor,
                                                         std::string_view aid);
net::awaitable<void> mark_conversation_read(db::pool& pool, const auth::user& actor,
                                            std::string_view cid, std::string_view my_domain = "");
net::awaitable<void> leave_conversation(db::pool& pool, const auth::user& actor,
                                        std::string_view cid, std::string_view my_domain = "");
net::awaitable<void> add_conversation_member(db::pool& pool, const auth::user& actor,
                                             std::string_view cid, std::string_view user_id,
                                             std::string_view my_domain = "");
// WebRTC call signaling: relays one opaque sealed envelope (blob/iv under the
// conversation's era, AAD ether-call:<cid>) to the named member targets —
// pg_notify to local call channels (only call-capable sockets subscribe to
// those), the fed outbox for remote ones. The report splits local targets by
// whether a capable socket was watching: offline targets will not answer
// this ring. federated is true when anything went out federated (the caller
// should kick the outbox loop). `hub` is the live socket registry; null skips
// the delivery check and reports every local target offline.
struct call_signal_report {
    bool federated{false};
    std::vector<std::string> delivered;
    std::vector<std::string> offline;
};
net::awaitable<call_signal_report> relay_call_signal(db::pool& pool, const auth::user& actor,
                                                     std::string_view cid, std::string_view blob,
                                                     std::string_view iv,
                                                     const std::vector<std::string>& targets,
                                                     std::string_view my_domain = "",
                                                     ether::http::ws_hub* hub = nullptr);

net::awaitable<std::optional<chat_identity>> get_chat_identity(db::pool& pool,
                                                               const auth::user& actor);
net::awaitable<void> put_chat_identity(db::pool& pool, const auth::user& actor,
                                       std::string_view public_key, std::string_view blob,
                                       std::string_view iv);
net::awaitable<std::vector<member_key>>
list_conversation_member_keys(db::pool& pool, const auth::user& actor, std::string_view cid);
net::awaitable<std::vector<key_bag>> list_conversation_keys(db::pool& pool, const auth::user& actor,
                                                            std::string_view cid);
// Writes the conversation's key bags as a new era (one above the current
// highest); wrapped_by is always the actor. mode "replace" (default) is the
// hard cut: it deletes every prior era first, so messages sealed under them
// become unreadable — this is how a member's new chat key takes effect.
// mode "extend" keeps prior eras: membership additions ride it, so existing
// members keep their history while the newcomer only receives the new era.
// Concurrent writers race on the era's unique key; the loser gets a 409.
// Returns the era the server assigned — callers must not guess it.
net::awaitable<int> put_conversation_keys(db::pool& pool, const auth::user& actor,
                                          std::string_view cid,
                                          const std::vector<std::pair<std::string, key_bag>>& bags,
                                          std::string_view mode = "replace",
                                          std::string_view my_domain = "");

// ---- office: WOPI host (in-browser document editing) ---------------------------

// Short-lived access tokens presented by the external editor service; they
// carry no Ether session and never outlive their TTL (1 h).
struct wopi_grant {
    auth::user user;
    std::string node_id;
    bool can_write{false};
};

// Mints a token for a node the actor can see; the write bit follows the
// actor's role. Returns the raw token (only its sha256 is stored).
net::awaitable<std::string> mint_wopi_token(db::pool& pool, const auth::user& actor,
                                            std::string_view nid);
// nullopt when the token is unknown, expired, or its user was disabled.
net::awaitable<std::optional<wopi_grant>> resolve_wopi_token(db::pool& pool,
                                                             std::string_view raw_token);

// LOCK bookkeeping; lock_value is the editor's opaque X-WOPI-Lock string.
struct wopi_lock {
    std::string lock_value;
    std::string user_id;
};
net::awaitable<std::optional<wopi_lock>> get_wopi_lock(db::pool& pool, std::string_view nid);
net::awaitable<void> set_wopi_lock(db::pool& pool, std::string_view nid, const wopi_lock& lock);
net::awaitable<void> clear_wopi_lock(db::pool& pool, std::string_view nid);

net::awaitable<std::vector<block_entry>> list_blocks(db::pool& pool, const auth::user& actor);
net::awaitable<block_entry> block_user_by_id(db::pool& pool, const auth::user& actor,
                                             std::string_view target_id);
net::awaitable<void> unblock_user(db::pool& pool, const auth::user& actor,
                                  std::string_view user_id);

// ---- social: friends ---------------------------------------------------------

struct friend_entry {
    std::string user_id;
    std::string username;
    std::string domain;
    std::string handle;   // bare username locally, user@domain for federated
    std::string presence; // local users only; shadows never hold sessions
};

struct friend_request_row {
    std::string id;      // friendships row id
    std::string user_id; // the other party
    std::string username;
    std::string domain;
    std::string handle;
    std::string state;     // pending|accepted|denied
    std::string direction; // "incoming" (I must answer) | "outgoing" (I asked)
    std::string created_at;
};

net::awaitable<std::vector<friend_entry>> list_friends(db::pool& pool, const auth::user& actor);

// target_id/username/domain arrive resolved by the route (local user or upserted shadow);
// my_domain addresses the peer on the wire for federated addressees.
net::awaitable<friend_request_row>
send_friend_request(db::pool& pool, const auth::user& actor, std::string_view target_id,
                    std::string_view target_username, std::string_view target_domain,
                    std::string_view my_domain, bool remote_already_delivered = false);
net::awaitable<std::vector<friend_request_row>> list_friend_requests(db::pool& pool,
                                                                     const auth::user& actor);
net::awaitable<void> accept_friend_request(db::pool& pool, const auth::user& actor,
                                           std::string_view request_id, std::string_view my_domain);
net::awaitable<void> deny_friend_request(db::pool& pool, const auth::user& actor,
                                         std::string_view request_id);
net::awaitable<void> unfriend(db::pool& pool, const auth::user& actor, std::string_view other_id,
                              std::string_view my_domain);

// Symmetric accepted friendship between two user ids.
net::awaitable<bool> are_friends(db::pool& pool, std::string_view a, std::string_view b);

// The federated principals (user@domain) holding any grant on a space — direct grants and
// group members alike; the addressing list for space-grant outbox events.
net::awaitable<std::vector<std::pair<std::string, std::string>>>
space_grant_federated_principals(db::pool& pool, std::string_view sid);

// Domains the keep-list must preserve on a revoke: friends, group members (any state) and the
// chat-footprint domains — so friends and groups survive a federation delete/return cycle.
net::awaitable<std::vector<std::string>> federation_keep_domains(db::pool& pool);

// Prunes shadow principals whose domain is no longer pinned, keeping every domain in
// `keep_domains` (boot only). Their grants and mirrored conversations go too; locals untouched.
net::awaitable<std::int64_t> prune_federation_shadows(db::pool& pool,
                                                      const std::vector<std::string>& keep_domains);

net::awaitable<void> delete_notification(db::pool& pool, const auth::user& actor,
                                         std::string_view id);
net::awaitable<void> clear_notifications(db::pool& pool, const auth::user& actor);
net::awaitable<void> consume_notifications(db::pool& pool, const auth::user& actor,
                                           std::string_view kind, std::string_view subject_id);
net::awaitable<std::vector<notification_row>> list_notifications(db::pool& pool,
                                                                 const auth::user& actor);
net::awaitable<std::int64_t> unread_notification_count(db::pool& pool, const auth::user& actor);
net::awaitable<void> mark_notifications_read(db::pool& pool, const auth::user& actor);

// Photo metadata extracted on commit for image files in any space.
struct stored_photo_meta {
    std::string taken_at;
    std::optional<double> lat;
    std::optional<double> lon;
    std::string make;
    std::string model;
    int width{0};
    int height{0};
    std::vector<std::string> tags;
};

net::awaitable<std::optional<stored_photo_meta>> read_photo_meta(db::pool& pool,
                                                                 std::string_view nid);
// EXIF for a whole listing in one query, keyed by node id (sort/group UI).
net::awaitable<std::map<std::string, stored_photo_meta>>
read_photo_meta_batch(db::pool& pool, std::string_view sid, const std::vector<node_info>& nodes);
net::awaitable<void> upsert_photo_meta(db::pool& pool, std::string_view nid, std::string_view sid,
                                       const image::photo_meta meta);
// Edits re-encode without EXIF, so dims move but capture data must stay.
net::awaitable<void> update_photo_meta_dims(db::pool& pool, std::string_view nid,
                                            std::string_view sid, int width, int height);

// Distinct gallery tags with how many photos carry each.
struct photo_tag_count {
    std::string tag;
    std::int64_t count{0};
};

// Paste-a-tag set/edit: replaces the photo's whole tag list (editor role).
net::awaitable<std::vector<std::string>> set_photo_tags(db::pool& pool, const auth::user& actor,
                                                        std::string_view nid,
                                                        std::vector<std::string> tags);
// Tag chips for the gallery filter row; viewers may read.
net::awaitable<std::vector<photo_tag_count>>
list_photo_tags(db::pool& pool, const auth::user& actor, std::string_view sid);
// Tag manager: renaming onto an existing tag merges them; delete strips the
// tag from every photo. Both editor-only, returning affected photo counts.
net::awaitable<std::int64_t> rename_photo_tag(db::pool& pool, const auth::user& actor,
                                              std::string_view sid, std::string_view from,
                                              std::string_view to);
net::awaitable<std::int64_t> delete_photo_tag(db::pool& pool, const auth::user& actor,
                                              std::string_view sid, std::string_view tag);

// ---- collaboration: grants, groups, shared-with-me ---------------------------

enum class access_role { none = 0, viewer = 1, editor = 2, owner = 3 };

struct grant_info {
    std::string id;
    std::string space_id;
    std::optional<std::string> node_id; // nullopt = whole space
    std::string principal_type;         // "user" | "group"
    std::string principal_id;
    std::string principal_name; // username or group name
    std::string role;           // "viewer" | "editor"
    // The sharer: a group member may re-share with their own groups, and can
    // revoke what they shared (empty on legacy rows).
    std::string granted_by;
    std::string created_at;
};

struct shared_entry {
    std::string grant_id;
    std::optional<std::string> group_name; // nullopt = direct user share
    std::string space_id;
    std::string space_name;
    std::string space_kind{"files"};
    std::optional<std::string> node_id; // nullopt = whole space
    std::string node_name;
    bool is_dir{true};
    std::int64_t size{0};
    std::string role;
    std::string owner_username;
    bool notify{false}; // space notifications are off unless enabled
};

struct group_info {
    std::string id;
    std::string name;
    bool owned{false};
    std::int64_t members{0};
    std::string owner_name; // display name of the owner (user@domain if federated)
    std::string created_at;
};

struct group_member_info {
    std::string user_id;
    std::string username;
    std::string added_at;
};

// Effective role of a user on a node: space owner, else the best grant on the
// node or an ancestor (user principal or via group membership).
net::awaitable<access_role> role_on_node(db::pool& pool, const auth::user& actor,
                                         const node_info& node);
net::awaitable<access_role> role_on_space(db::pool& pool, const auth::user& actor,
                                          std::string_view sid);

// Grants are managed by the space owner only. User principals are addressed
// by username; group principals by group id (must be owned by the actor).
net::awaitable<grant_info> create_grant(db::pool& pool, const auth::user& actor,
                                        const std::optional<std::string>& node_id,
                                        std::string_view sid, std::string_view principal_type,
                                        std::string_view principal, std::string_view role);
// Id-addressed user grant (username lookup cannot express it). Grant
// lists show the display name.
net::awaitable<grant_info> create_grant_for_user_id(db::pool& pool, const auth::user& actor,
                                                    const std::optional<std::string>& node_id,
                                                    std::string_view sid, std::string_view user_id,
                                                    std::string_view role);
net::awaitable<std::vector<grant_info>> list_node_grants(db::pool& pool, const auth::user& actor,
                                                         std::string_view nid);
net::awaitable<std::vector<grant_info>> list_space_grants(db::pool& pool, const auth::user& actor,
                                                          std::string_view sid);
net::awaitable<void> revoke_grant(db::pool& pool, const auth::user& actor, std::string_view id);
net::awaitable<std::vector<shared_entry>> shared_with_me(db::pool& pool, const auth::user& actor);

net::awaitable<group_info> create_group(db::pool& pool, const auth::user& actor,
                                        std::string_view name);
net::awaitable<std::vector<group_info>> list_groups(db::pool& pool, const auth::user& actor);
net::awaitable<void> delete_group(db::pool& pool, const auth::user& actor, std::string_view gid);
// Hands group ownership to a current member (owner only; direct — groups
// carry no storage accounting).
net::awaitable<void> transfer_group(db::pool& pool, const auth::user& actor, std::string_view gid,
                                    std::string_view to_user_id);

// ---- space ownership transfer (two-phase: offer, then accept) -----------------

struct space_transfer_in {
    std::string space_id;
    std::string space_name;
    std::string from_username;
    std::string created_at;
};

struct space_transfer_out {
    std::string space_id;
    std::string space_name;
    std::string to_username;
    std::string created_at;
};

struct space_transfers {
    std::vector<space_transfer_in> incoming;
    std::vector<space_transfer_out> outgoing;
};

// Owner offers ownership to a member who can already see the space. Storage
// billing follows the owner, so the recipient must accept before anything
// moves; one pending offer per space (re-offering replaces it).
net::awaitable<void> offer_space_ownership(db::pool& pool, const auth::user& actor,
                                           std::string_view sid, std::string_view to_user_id);
net::awaitable<void> accept_space_ownership(db::pool& pool, const auth::user& actor,
                                            std::string_view sid);
net::awaitable<void> decline_space_ownership(db::pool& pool, const auth::user& actor,
                                             std::string_view sid);
net::awaitable<void> cancel_space_ownership(db::pool& pool, const auth::user& actor,
                                            std::string_view sid);
net::awaitable<space_transfers> list_space_transfers(db::pool& pool, const auth::user& actor);

net::awaitable<std::vector<group_member_info>>
list_group_members(db::pool& pool, const auth::user& actor, std::string_view gid);
net::awaitable<group_member_info> add_group_member(db::pool& pool, const auth::user& actor,
                                                   std::string_view gid, std::string_view username);

// Id-based variant. Returns the member's display name.
net::awaitable<group_member_info> add_group_member_by_id(db::pool& pool, const auth::user& actor,
                                                         std::string_view gid,
                                                         std::string_view user_id);
net::awaitable<void> remove_group_member(db::pool& pool, const auth::user& actor,
                                         std::string_view gid, std::string_view uid);

// ---- rss spaces ---------------------------------------------------------------

// Feeds: editors subscribe a space to RSS/Atom URLs, the server fetches
// outward (scraper's guard applies) and stores items; the space renders a
// merged news timeline. Summaries keep the feed's raw HTML — sanitized at
// render, never trusted.
struct feed {
    std::string id;
    std::string url;
    std::string title;
    std::string last_error;
    std::string last_fetched_at; // '' until the first successful or attempted fetch
    bool can_edit{false};        // add/remove/refresh are editor moves
};

struct feed_item {
    std::string id;
    std::string feed_id;
    std::string feed_title;
    std::string title;
    std::string link;
    std::string author;
    std::string summary;
    std::string published_at; // '' when the feed gave no usable date
    bool read{false};
};

net::awaitable<feed> add_feed(db::pool& pool, const auth::user& actor, std::string_view sid,
                              std::string_view url);
// Feeds plus the space-level editability: with zero feeds the page still has
// to know whether the add form belongs.
struct feed_listing {
    std::vector<feed> feeds;
    bool can_edit{false};
};
net::awaitable<feed_listing> list_feeds(db::pool& pool, const auth::user& actor,
                                        std::string_view sid);
net::awaitable<void> remove_feed(db::pool& pool, const auth::user& actor, std::string_view sid,
                                 std::string_view fid);
// Fetch one feed right now and return it refreshed.
net::awaitable<feed> refresh_feed(db::pool& pool, const auth::user& actor, std::string_view sid,
                                  std::string_view fid);
// `before` is an RFC3339-ish published_at cursor ('' = newest page); rows come
// newest first across the space's feeds, with the actor's read marks joined on.
net::awaitable<std::vector<feed_item>> list_feed_items(db::pool& pool, const auth::user& actor,
                                                       std::string_view sid,
                                                       std::string_view before);
net::awaitable<void> mark_feed_item_read(db::pool& pool, const auth::user& actor,
                                         std::string_view sid, std::string_view iid, bool read);
net::awaitable<void> mark_all_feed_items_read(db::pool& pool, const auth::user& actor,
                                              std::string_view sid);

// One poll pass: fetch every feed whose next_fetch_at is due, merge items,
// prune to the newest per feed, schedule the next round. The feed loop in
// etherd calls this; per-feed failures land in last_error, not an exception.
net::awaitable<int> fetch_due_feeds(db::pool& pool);

// ---- audio spaces ---------------------------------------------------------------

// The audio kind is files-shaped: tracks are ordinary nodes (tray sync and
// backups unchanged) plus per-file durations and one shared transport per
// space. Editors write the transport; listeners extrapolate its position
// from updated_at, so a control is one write and no heartbeat traffic.
struct audio_track {
    std::string id;
    std::string name;
    std::int64_t size{0};
    std::int64_t duration_ms{0}; // 0 until measured (see audio_meta)
    // Commit-time tag extraction (057): blank/false when the file carries no
    // tags or was too big to index.
    std::string title;
    std::string artist;
    std::string album;
    std::string album_artist;
    std::string genre;
    std::string codec;
    int track_no{0};
    int disc_no{0};
    int year{0};
    int bitrate_kbps{0};
    int sample_rate_hz{0};
    int channels{0};
    bool has_cover{false};
};

struct audio_player_state {
    std::string node_id; // '' when nothing is queued
    std::int64_t position_ms{0};
    bool playing{false};
    std::int64_t version{0};       // optimistic-concurrency token for editor writes
    std::int64_t updated_at_ms{0}; // server clock anchor for position extrapolation
    std::int64_t server_now_ms{0}; // lets clients estimate their clock offset
    std::int64_t duration_ms{0};   // queued track's duration, 0 when unknown/absent
    // Queue context: a playing playlist the advance loop walks. Empty when
    // the transport rides the name-ordered list.
    std::string playlist_id;
    std::int64_t playlist_pos{0}; // the current item's position
    std::string repeat_mode{"off"};
    bool can_edit{false};
};

net::awaitable<std::vector<audio_track>> audio_tracks(db::pool& pool, const auth::user& actor,
                                                      std::string_view sid);
// Commit-time tag storage for one track: what etheraudio extracted, written
// to audio_meta (and the deduped cover table). Call only for files a tag
// format can parse; skipped files keep whatever their row already holds.
net::awaitable<void> upsert_audio_meta(db::pool& pool, std::string_view nid, std::string_view sid,
                                       const ether::audio::audio_meta_data& meta);
net::awaitable<audio_player_state> get_audio_player(db::pool& pool, const auth::user& actor,
                                                    std::string_view sid);
// The optional playlist fields: outer optional = the field was in the body
// (inner nullopt clears the queue context); repeat_mode updates alone.
net::awaitable<audio_player_state> set_audio_player(
    db::pool& pool, const auth::user& actor, std::string_view sid,
    const std::optional<std::string>& node_id, std::int64_t position_ms, bool playing,
    std::int64_t expected_version, const std::optional<std::optional<std::string>>& playlist_id,
    const std::optional<std::int64_t>& playlist_pos, const std::optional<std::string>& repeat_mode);
// Durations arrive from clients (upload measurement, lazy fill for
// tray-synced files); any space member may record one, it is derived data.
net::awaitable<void> set_audio_duration(db::pool& pool, const auth::user& actor,
                                        std::string_view nid, std::int64_t duration_ms);

// ---- audio playlists --------------------------------------------------------------

struct audio_playlist {
    std::string id;
    std::string name;
    std::int64_t track_count{0}; // live items only
    std::string updated_at;
};

struct audio_playlist_entry {
    audio_track track;
    std::int64_t position{0}; // the item's stored position; gaps survive deletes
};

struct audio_playlist_full {
    std::string id;
    std::string name;
    std::vector<audio_playlist_entry> tracks; // ordered; trashed tracks drop out
};

net::awaitable<std::vector<audio_playlist>>
audio_playlists_list(db::pool& pool, const auth::user& actor, std::string_view sid);
net::awaitable<audio_playlist> audio_playlist_create(db::pool& pool, const auth::user& actor,
                                                     std::string_view sid, std::string_view name);
net::awaitable<audio_playlist_full> audio_playlist_get(db::pool& pool, const auth::user& actor,
                                                       std::string_view sid, std::string_view plid);
// name and node_ids are independent: either one rewrites that aspect (items
// are a full replace — send the complete ordered list).
net::awaitable<audio_playlist>
audio_playlist_put(db::pool& pool, const auth::user& actor, std::string_view sid,
                   std::string_view plid, const std::optional<std::string>& name,
                   const std::optional<std::vector<std::string>>& node_ids);
net::awaitable<void> audio_playlist_delete(db::pool& pool, const auth::user& actor,
                                           std::string_view sid, std::string_view plid);

// ---- musicbrainz -------------------------------------------------------------------
// Opt-in, review-then-apply enrichment: the server proxies MusicBrainz's
// documented API (1 rps, verified TLS) and writes the CHOSEN fields to the
// side table. Committed audio files are never rewritten.

struct mb_fetch_result {
    int status{0};
    std::string mime;
    std::string body;
};

// Injectable at this boundary so tests never touch the network; empty means
// the real fetch_mb (allowlist + verified TLS + 1 rps spacing).
using musicbrainz_fetcher =
    std::function<net::awaitable<std::optional<mb_fetch_result>>(const std::string& url)>;

struct musicbrainz_fields {
    std::string title;
    std::string artist;
    std::string album;
    std::string album_artist;
    int track_no{0};
    int year{0};
    // Empty keeps the committed genre (COALESCE, like every other field).
    std::string genre;
};

net::awaitable<std::string> musicbrainz_search(db::pool& pool, const auth::user& actor,
                                               std::string_view sid, std::string_view query,
                                               std::string_view entity,
                                               const musicbrainz_fetcher& fetch = {});
// A release's normalized track list (position, title, artist, length) for
// the album-match flow: one lookup covers a whole folder of files.
net::awaitable<std::string> musicbrainz_release(db::pool& pool, const auth::user& actor,
                                                std::string_view sid, std::string_view release_id,
                                                const musicbrainz_fetcher& fetch = {});
// Fields are optional (empty string / 0 = keep what the track has);
// duration_ms seeds the row for untagged files (0 = placeholder).
net::awaitable<void> musicbrainz_apply(db::pool& pool, const auth::user& actor,
                                       std::string_view nid, const musicbrainz_fields& fields,
                                       std::string_view release_id, std::int64_t duration_ms,
                                       bool cover, const musicbrainz_fetcher& fetch = {});

// Advance players whose extrapolated position passed their track's end.
// The audio loop in etherd ticks this; each advance is version-guarded, so
// an editor acting in the same instant wins and the loop moves on.
net::awaitable<int> advance_audio_players(db::pool& pool);

} // namespace ether::sync
