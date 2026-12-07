#pragma once

#include <cstddef>
#include <filesystem>
#include <span>
#include <string>
#include <vector>

#include <ether/store/crypt.hpp>

namespace ether::store {

// On-disk envelope: header (magic, version, flags, plain size) + payload.
// Payload is zstd output; when encrypted it carries the AEAD tag appended.
struct envelope {
    bool encrypted{false};
    bool compressed{false};
    std::uint64_t plain_size{0};
    std::vector<std::byte> payload;
};

std::vector<std::byte> encode_envelope(const envelope& env);
// Throws std::runtime_error on malformed input.
envelope decode_envelope(std::span<const std::byte> data);

// Content-addressed object store: objects/<2 hex>/<rest of hex>, written via
// tmp + rename with fsync so a crash never leaves a partial visible object.
class object_store {
  public:
    explicit object_store(std::filesystem::path root);

    void ensure_layout();
    void sweep_tmp(); // boot-time crash recovery: remove stale tmp files
    bool exists(const std::string& hex_hash);
    // Idempotent: an existing object is left untouched.
    void put(const std::string& hex_hash, std::span<const std::byte> data);
    // Throws std::runtime_error when the object is missing or unreadable.
    std::vector<std::byte> get(const std::string& hex_hash);
    bool erase(const std::string& hex_hash);
    std::vector<std::string> list_objects();

    [[nodiscard]] const std::filesystem::path& root() const { return root_; }
    [[nodiscard]] std::filesystem::path object_path(const std::string& hex_hash) const;

  private:
    std::filesystem::path root_;
    std::filesystem::path tmp_dir_;
};

// Loads master.key from root, creating it (32 random bytes, mode 0600) when
// absent. Throws std::runtime_error on I/O or size errors.
master_key load_or_create_master_key(const std::filesystem::path& root);

} // namespace ether::store
