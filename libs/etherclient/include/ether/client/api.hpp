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

// Typed wrapper over the etherd REST API. All calls throw client_error on
// non-2xx responses.
class api_client {
  public:
    // tls=true dials https (wss for events); verify=false accepts self-signed
    // certificates — the LAN deployment default.
    api_client(std::string host, std::string port, bool tls = false, bool verify = true);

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

    std::vector<remote_space> list_spaces();
    remote_space create_space(std::string_view name, std::string_view kind = "files");
    std::vector<remote_node> list_children(std::string_view space_id,
                                           const std::optional<std::string>& parent_id);
    std::vector<remote_change> pull_changes(std::string_view space_id, std::int64_t cursor,
                                            std::int64_t limit = 500);
    std::vector<std::byte> download(std::string_view node_id);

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

    // Raw admin passthrough: the caller parses the JSON payload (etherctl
    // prints it; the web console shapes it itself).
    std::string admin_get(std::string_view path);
    std::string admin_send(std::string_view method, std::string_view path,
                           std::string_view body_json);

    [[nodiscard]] const std::string& username() const noexcept { return username_; }

  private:
    http_response send_json(std::string_view target, std::string_view body_text);
    http_response send(std::string_view method, std::string_view target,
                       std::span<const std::byte> body, std::string_view content_type);

    http_transport http_;
    std::string token_;
    std::string username_;
};

} // namespace ether::client
