#pragma once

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

struct remote_post {
    std::string id;
    std::optional<std::string> parent_id; // nullopt = thread root
    std::string author_email;
    std::string title;
    std::string body_md;
    std::string created_at;
};

struct remote_photo_meta {
    std::string taken_at;
    std::optional<double> lat;
    std::optional<double> lon;
    std::string make;
    std::string model;
    int width{0};
    int height{0};
};

struct remote_group {
    std::string id;
    std::string name;
    bool owned{false};
    std::int64_t members{0};
};

struct group_member {
    std::string user_id;
    std::string email;
};

// Typed wrapper over the etherd REST API. All calls throw client_error on
// non-2xx responses.
class api_client {
  public:
    // tls=true dials https (wss for events); verify=false accepts self-signed
    // certificates — the LAN deployment default.
    api_client(std::string host, std::string port, bool tls = false, bool verify = true);

    [[nodiscard]] const std::string& token() const noexcept { return token_; }
    void set_token(std::string token) { token_ = std::move(token); }

    void register_account(std::string_view email, std::string_view password);
    void login(std::string_view email, std::string_view password);
    void logout();
    bool token_valid();

    std::vector<remote_space> list_spaces();
    remote_space create_space(std::string_view name, std::string_view kind = "files");
    // Owner soft delete; the space stays recoverable for the grace window.
    void delete_space(std::string_view space_id);
    void restore_space(std::string_view space_id);
    struct deleted_space_row {
        std::string id;
        std::string name;
        std::string kind;
        std::string deleted_at;
        int days_left{0};
    };
    std::vector<deleted_space_row> deleted_spaces();
    void change_password(std::string_view current, std::string_view next);
    std::vector<remote_node> list_children(std::string_view space_id,
                                           const std::optional<std::string>& parent_id);
    std::vector<std::byte> download(std::string_view node_id);
    std::vector<std::byte> thumbnail(std::string_view node_id, int size = 256);

    // Native spaces: message board (markdown bodies) and photo metadata.
    std::vector<remote_post> list_posts(std::string_view space_id);
    remote_post create_post(std::string_view space_id, std::string_view body_md,
                            const std::optional<std::string>& parent_id = std::nullopt,
                            std::string_view title = "");
    remote_photo_meta photo_meta(std::string_view node_id);

    // Hash-addressed dedup path: the server verifies the declared hash.
    // put_chunk expects zstd-compressed bytes; the hash covers the plaintext.
    bool chunk_exists(std::string_view hash_hex);
    void put_chunk(std::string_view hash_hex, std::span<const std::byte> compressed);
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

    std::vector<remote_group> list_groups();
    remote_group create_group(std::string_view name);
    void delete_group(std::string_view group_id);
    std::vector<group_member> list_group_members(std::string_view group_id);
    group_member add_group_member(std::string_view group_id, std::string_view email);
    void remove_group_member(std::string_view group_id, std::string_view user_id);

    // Raw admin passthrough: the caller parses the JSON payload (etherctl
    // prints it; the Qt/Web consoles shape it themselves).
    std::string admin_get(std::string_view path);
    std::string admin_send(std::string_view method, std::string_view path,
                           std::string_view body_json);

    [[nodiscard]] const std::string& email() const noexcept { return email_; }

  private:
    http_response send_json(std::string_view target, std::string_view body_text);
    http_response send(std::string_view method, std::string_view target,
                       std::span<const std::byte> body, std::string_view content_type);

    http_transport http_;
    std::string token_;
    std::string email_;
};

} // namespace ether::client
