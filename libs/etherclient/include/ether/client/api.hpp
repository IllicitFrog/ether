#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <ether/client/http.hpp>

namespace ether::client {

struct remote_space {
    std::string id;
    std::string name;
    std::string kind{"files"};
    std::int64_t seq{0};
};

struct remote_node {
    std::string id;
    std::string space_id;
    std::optional<std::string> parent_id;
    std::string name;
    bool is_dir{false};
    std::int64_t size{0};
    std::optional<std::string> current_version_id;
};

// One journal row (GET /spaces/{sid}/changes) — the delta feed the sync
// engine consumes instead of re-walking the whole remote tree per pass.
struct remote_change {
    std::int64_t seq{0};
    std::string node_id;
    std::string kind; // created | committed | renamed | moved | restored | trashed | purged
    std::string name;
    std::optional<std::string> parent_id;
    std::optional<std::string> version_id;
    bool is_dir{false};
    std::int64_t size{0};
};

struct manifest_chunk {
    std::string hash_hex;
    std::uint64_t size{0};
    std::uint64_t offset{0};
};

struct commit_outcome {
    remote_node node;
    std::string version_id;
    bool conflict_copied{false};
};

struct notification {
    std::string id;
    std::string kind; // space | board | message | transfer
    std::string title;
    std::string body;
    std::string link;
    bool unread{false};
    std::string created_at;
};

struct vault_meta {
    std::string id;
    std::string name;
    std::string kdf;
    std::string salt;
    std::int64_t iterations{0};
    std::string check_blob;
};

// Folder names travel sealed under the vault key, like entry bodies.
struct vault_folder {
    std::string id;
    std::string name_blob;
    std::string name_iv;
    std::int64_t position{0};
};

struct chat_member_key {
    std::string user_id;
    std::string username;
    std::string public_key;
};

struct chat_key_bag {
    std::string user_id;
    std::string wrapped_by;
    // Wrapper's public key at listing time: eras wrapped by a since-departed
    // member still unwrap (their wraps outlive their membership).
    std::string wrapped_by_key;
    std::string blob;
    std::string iv;
    int generation{0}; // key era the wrap belongs to
};

struct chat_member {
    std::string id;
    std::string username;
    bool call_ready{false}; // a call-capable client (tray, phone) is live
    bool unread_member{false};
};

struct chat_conversation {
    std::string id;
    std::string kind; // dm | group
    std::string title;
    std::int64_t unread{0};
    std::vector<chat_member> members;
};

struct chat_message {
    std::string id;
    std::string sender_id;
    std::string sender_username;
    std::string body; // base64 ciphertext (plaintext for legacy rows)
    std::string iv;   // '' marks a legacy plaintext row
    std::string created_at;
    int key_generation{0}; // key era the body is sealed under
    // Attached file, when the message carries one. The bytes stay
    // server-side; readers fetch them and decrypt with the message's era key.
    std::string attachment_id;
    std::string attachment_name;
    std::string attachment_mime;
    std::int64_t attachment_size{0}; // plaintext byte count
    std::string attachment_iv;
    // Era the attachment bytes were sealed under; nullopt on legacy rows.
    std::optional<int> attachment_key_generation;
    bool has_attachment() const { return !attachment_id.empty(); }
};

// An attachment's opaque ciphertext (base64), fetched for decryption.
struct chat_attachment_data {
    std::string conversation_id;
    std::string name;
    std::string mime;
    std::string iv;
    std::string data;
};

struct chat_identity_row {
    std::string public_key;
    std::string blob;
    std::string iv;
};

// One entry of the merged people directory (GET /api/v1/chat/people): local
// users plus the caller's own accepted friends — a remote server's directory
// is never listed.
struct chat_person_info {
    std::string id;
    std::string username;
    std::string domain;
    std::string handle;
    bool has_chat_key{false};
};

struct note_line {
    std::string text;
    std::string author; // lines keep whoever wrote them
};

// A note card of a notes space: a title plus lines with per-line authorship.
// Bodies are plain text server-side (the server diffs lines by author), so no
// crypto rides this surface.
struct note {
    std::string id;
    std::string author; // who created the card — never changes
    std::string title;
    std::vector<note_line> lines;
    std::string created_at;
    std::string updated_at;
    std::optional<std::string> edited_by; // last hand on the card, when any
    bool pinned{false};
    bool can_edit{false};
    bool can_delete{false};
    bool can_pin{false};
};

// An account a contact card is linked to, with its live presence.
struct linked_account {
    std::string id;
    std::string username;
    std::string domain;
    std::string handle;
    std::string presence; // '' | online | away
};

struct contact_entry {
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
    bool can_edit{false};
    bool can_delete{false};
};

// Write payload for contact create/update; linked_user_id nullopt = unlink.
struct contact_input {
    std::string name;
    std::string organization;
    std::vector<std::string> emails;
    std::vector<std::string> phones;
    std::string address;
    std::string birthday;
    std::string notes;
    std::optional<std::string> linked_user_id;
};

// One entry of GET /api/v1/shared-with-me: a space someone else grants the
// caller access to (node_id set marks a files-space node share). Federated
// registry rows (grant_id empty) name origin-side spaces the local routes
// cannot serve directly.
struct shared_entry {
    std::string grant_id;
    std::string space_id;
    std::string space_name;
    std::string space_kind;
    std::optional<std::string> node_id;
    std::string node_name;
    bool is_dir{false};
    std::int64_t size{0};
    std::string role; // viewer | editor
    std::string owner_username;
    std::optional<std::string> group_name;
};

// Typed wrapper over the etherd REST API. All calls throw client_error on
// non-2xx responses.
class api_client {
  public:
    // tls=true dials https (wss for events); verify=false accepts self-signed
    // certificates — the LAN deployment default.
    api_client(std::string host, std::string port, bool tls = false, bool verify = true);

    // A sibling client: same server, credentials, and pin, but its own
    // connection. Chunk uploads parallelize across siblings; credentials are
    // captured at clone time.
    [[nodiscard]] api_client sibling() const;

    [[nodiscard]] const std::string& token() const noexcept { return token_; }
    void set_token(std::string token) { token_ = std::move(token); }

    // Certificate pinning for self-signed LAN servers: pin the fingerprint
    // captured after a first login, then every later connection verifies
    // against it. fingerprint() reads what the last TLS handshake served.
    void set_pinned_cert(std::string sha256_hex) { http_.set_pinned_cert(std::move(sha256_hex)); }
    [[nodiscard]] const std::string& fingerprint() const noexcept {
        return http_.last_cert_fingerprint();
    }

    void register_account(std::string_view username, std::string_view password);
    void login(std::string_view username, std::string_view password);
    void logout();
    bool token_valid();
    // Credential-free handshake so fingerprint() reports the cert before
    // any password rides the connection. Never throws; false when unreachable.
    bool ping();

    std::vector<remote_space> list_spaces();
    remote_space create_space(std::string_view name, std::string_view kind = "files");
    std::vector<remote_node> list_children(std::string_view space_id,
                                           const std::optional<std::string>& parent_id);
    std::vector<remote_change> pull_changes(std::string_view space_id, std::int64_t cursor,
                                            std::int64_t limit = 500);
    // Streams the node's content through sink (return false to cancel): a
    // multi-gigabyte pull never holds the whole file in RAM. Any non-2xx
    // throws before the first chunk.
    void download_to(std::string_view node_id, const body_sink& sink);

    // Server-reported version (unauthenticated): the tray compares its own
    // build against it to warn the user when they differ. Throws on servers
    // too old to answer the route.
    std::string server_version();

    // Hash-addressed dedup path: the server verifies the declared hash.
    // put_chunk expects zstd-compressed bytes; the hash covers the plaintext.
    void put_chunk(std::string_view hash_hex, std::span<const std::byte> compressed);
    // Which of the hashes the server does not store yet — one request.
    std::vector<std::string> missing_chunks(std::span<const std::string> hash_hex);
    // Bulk ingest: one request carrying up to 64 compressed chunks, framed as
    // u32_le length | 32 raw hash bytes | payload. Idempotent like put_chunk.
    void put_chunks_batch(std::span<const std::pair<std::string, std::vector<std::byte>>> chunks);
    commit_outcome create_file(std::string_view space_id, const std::optional<std::string>& parent,
                               std::string_view name, const std::vector<manifest_chunk>& chunks,
                               std::uint64_t size);
    commit_outcome new_version(std::string_view node_id, std::string_view base_version,
                               const std::vector<manifest_chunk>& chunks, std::uint64_t size);
    remote_node mkdir(std::string_view space_id, const std::optional<std::string>& parent,
                      std::string_view name);
    void trash(std::string_view node_id);
    // Full upload path: FastCDC + BLAKE3 + hash-addressed chunk upload, then
    // manifest commit. Works for new files and (node_id set) new versions.
    commit_outcome upload_file(const std::filesystem::path& path, std::string_view space_id,
                               const std::optional<std::string>& parent,
                               const std::optional<std::string>& node_id,
                               const std::optional<std::string>& base_version);

    // ---- disaster recovery (admin role) ------------------------------------
    // One page of the chunk-store manifest; `next` continues the listing.
    struct manifest_page {
        std::vector<std::string> hashes;
        std::optional<std::string> next;
    };
    manifest_page admin_store_manifest(const std::optional<std::string>& after,
                                       std::uint64_t limit);
    std::vector<std::byte> admin_store_object(std::string_view hash);
    // The master key bytes; throws client_error 404 on an unencrypted store.
    std::vector<std::byte> admin_store_key();
    // The server's pg_dump (custom format) — long read budget on purpose:
    // weak hardware dumps for minutes before bytes start flowing.
    std::vector<std::byte> admin_db_dump();
    // Restore-mode write side: objects go straight into the empty store,
    // dump pieces and the staged key into the server's staging area.
    void admin_restore_put_object(std::string_view hash, std::span<const std::byte> bytes);
    void admin_restore_put_db_piece(unsigned seq, std::span<const std::byte> bytes);
    void admin_restore_put_key(std::span<const std::byte> bytes);
    // Assembles the staged pieces server-side and seals the declaration.
    std::string admin_restore_finalize(std::uint64_t dump_size, std::string_view dump_blake3,
                                       std::uint64_t objects);
    // Drives the pg_restore import + restart (the admin page's Apply button
    // calls the same endpoint; etherctl only polls for the restart).
    std::string admin_restore_status();

    // Raw admin passthrough: the caller parses the JSON payload (etherctl
    // prints it; the web console shapes it itself).
    std::string admin_get(std::string_view path);
    std::string admin_send(std::string_view method, std::string_view path,
                           std::string_view body_json);

    // Notifications (latest 100, newest first).
    std::vector<notification> notifications();
    void delete_notification(std::string_view id);

    // Vault: the key material stays client-side — the api only moves sealed
    // blobs. nullopt when the account has no vault yet.
    std::optional<vault_meta> vault();
    struct vault_item {
        std::string id;
        std::string blob;      // base64 ciphertext||tag
        std::string iv;        // base64 12-byte nonce
        std::string folder_id; // '' when unfiled
    };
    std::vector<vault_item> vault_items();
    struct vault_item_created {
        std::string id;
    };
    vault_item_created create_vault_item(std::string_view blob, std::string_view iv,
                                         const std::optional<std::string>& folder_id);
    // Reparents an entry between folders (nullopt = unfile). blob/iv are
    // passed through: the route rewrites them, so callers echo what they hold.
    void move_vault_item(std::string_view id, std::string_view blob, std::string_view iv,
                         const std::optional<std::string>& folder_id);
    void delete_vault_item(std::string_view id);

    std::vector<vault_folder> vault_folders();
    std::string create_vault_folder(std::string_view name_blob, std::string_view name_iv);
    void rename_vault_folder(std::string_view id, std::string_view name_blob,
                             std::string_view name_iv);
    void delete_vault_folder(std::string_view id);

    // Chat (end-to-end encrypted; bodies travel as sealed blobs).
    std::string me_id();                              // own user id from /api/v1/me
    std::optional<chat_identity_row> chat_identity(); // nullopt when none registered
    void put_chat_identity(const std::string& public_key, const std::string& blob,
                           const std::string& iv);
    std::vector<chat_conversation> list_conversations();
    std::vector<chat_message> conversation_messages(std::string_view cid);
    std::vector<chat_member_key> conversation_member_keys(std::string_view cid);
    std::vector<chat_key_bag> conversation_key_bags(std::string_view cid);
    // Writes the bags as a new key era (the server numbers it; a set on a
    // conversation with no prior bags lands on era 0).
    int put_conversation_key_bags(std::string_view cid, const std::vector<chat_key_bag>& bags);
    // key_generation omitted (the tray's default) lands the message on the
    // conversation's current era; attachment_id (from send_chat_attachment)
    // claims a previously uploaded file.
    chat_message send_chat_message(std::string_view cid, std::string_view blob, std::string_view iv,
                                   const std::optional<int>& key_generation = std::nullopt,
                                   std::string_view attachment_id = "");
    // Uploads sealed attachment bytes and returns their id; the send_chat_message
    // that carries it claims it. key_generation = sealing era (cut-era refusal).
    std::string send_chat_attachment(std::string_view cid, std::string_view name,
                                     std::string_view mime, std::string_view iv,
                                     std::string_view data,
                                     const std::optional<int>& key_generation = std::nullopt);
    chat_attachment_data get_chat_attachment(std::string_view aid);
    void mark_conversation_read(std::string_view cid);

    // The merged people directory (locals + the caller's own friends), the
    // source for the new-chat picker and contact-account linking.
    std::vector<chat_person_info> chat_people();
    chat_conversation create_conversation(const std::vector<std::string>& member_ids,
                                          std::string_view title);

    // Notes spaces: card browsing and line appends — the tray reads and
    // quick-adds; card create/delete/pin stay in the web app.
    std::vector<note> list_notes(std::string_view sid);
    note update_note(std::string_view sid, std::string_view nid, std::string_view title,
                     std::string_view body);

    // Contacts spaces: the address book.
    std::vector<contact_entry> list_contacts(std::string_view sid, std::string_view query);
    contact_entry create_contact(std::string_view sid, const contact_input& input);
    contact_entry update_contact(std::string_view sid, std::string_view cid,
                                 const contact_input& input);
    void delete_contact(std::string_view sid, std::string_view cid);

    // Spaces others share with the caller; list_spaces() is owned-only.
    std::vector<shared_entry> shared_with_me();

    // Relays one sealed call-signal envelope to the named members; the
    // server gates on membership, delivers only to call-capable sockets and
    // reports which targets had one live (the rest are offline — a ring to
    // them would hang unanswered).
    struct call_signal_report {
        std::vector<std::string> delivered;
        std::vector<std::string> offline;
    };
    call_signal_report post_call_signal(std::string_view cid, const std::vector<std::string>& to,
                                        std::string_view blob, std::string_view iv);

    [[nodiscard]] const std::string& username() const noexcept { return username_; }

  private:
    static constexpr std::chrono::seconds kDefaultBudget{60};
    http_response admin_raw(std::string_view method, std::string_view target,
                            std::span<const std::byte> body, std::string_view content_type,
                            std::chrono::seconds budget = kDefaultBudget);
    http_response send_json(std::string_view target, std::string_view body_text);
    http_response send_json(std::string_view method, std::string_view target,
                            std::string_view body_text);
    http_response send(std::string_view method, std::string_view target,
                       std::span<const std::byte> body, std::string_view content_type);

    std::string host_;
    std::string port_;
    bool tls_{false};
    bool verify_{true};
    http_transport http_;
    std::string token_;
    std::string username_;
};

} // namespace ether::client
