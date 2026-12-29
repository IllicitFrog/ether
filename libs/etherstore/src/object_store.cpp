#include "ether/store/object_store.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>

#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>

#include <openssl/rand.h>

namespace ether::store {
namespace {

constexpr std::array<std::byte, 4> kMagic = {std::byte{'E'}, std::byte{'O'}, std::byte{'B'},
                                             std::byte{'J'}};
constexpr std::size_t kHeaderSize = 16;
constexpr std::uint64_t kMaxPlainSize = 512ull * 1024 * 1024;

void fsync_dir(const std::filesystem::path& dir) {
    const int fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        throw std::runtime_error{"cannot open directory for fsync: " + dir.string()};
    }
    if (::fsync(fd) != 0) {
        ::close(fd);
        throw std::runtime_error{"fsync failed on directory: " + dir.string()};
    }
    ::close(fd);
}

void write_all(int fd, std::span<const std::byte> data) {
    std::size_t done = 0;
    while (done < data.size()) {
        const ssize_t written = ::write(fd, data.data() + done, data.size() - done);
        if (written < 0) {
            throw std::runtime_error{"write failed"};
        }
        done += static_cast<std::size_t>(written);
    }
}

std::string random_suffix() {
    std::array<unsigned char, 8> raw{};
    if (RAND_bytes(raw.data(), static_cast<int>(raw.size())) != 1) {
        throw std::runtime_error{"RAND_bytes failed"};
    }
    char hex[17];
    for (std::size_t i = 0; i < raw.size(); ++i) {
        std::snprintf(hex + i * 2, 3, "%02x", raw[i]);
    }
    return std::string{hex, 16};
}

void put_u16(std::vector<std::byte>& out, std::uint16_t value) {
    out.push_back(static_cast<std::byte>(value & 0xFF));
    out.push_back(static_cast<std::byte>((value >> 8) & 0xFF));
}

void put_u64(std::vector<std::byte>& out, std::uint64_t value) {
    for (int shift = 0; shift < 64; shift += 8) {
        out.push_back(static_cast<std::byte>((value >> shift) & 0xFF));
    }
}

std::uint64_t get_u64(const std::byte* data) {
    std::uint64_t value = 0;
    for (int shift = 0; shift < 64; shift += 8) {
        value |= static_cast<std::uint64_t>(static_cast<unsigned char>(data[shift / 8])) << shift;
    }
    return value;
}

} // namespace

std::vector<std::byte> encode_envelope(const envelope& env) {
    std::vector<std::byte> out;
    out.reserve(kHeaderSize + env.payload.size());
    out.insert(out.end(), kMagic.begin(), kMagic.end());
    out.push_back(std::byte{1}); // version
    std::uint8_t flags = 0;
    if (env.encrypted) {
        flags |= 0x01;
    }
    if (env.compressed) {
        flags |= 0x02;
    }
    out.push_back(static_cast<std::byte>(flags));
    put_u16(out, 0); // reserved
    put_u64(out, env.plain_size);
    out.insert(out.end(), env.payload.begin(), env.payload.end());
    return out;
}

envelope decode_envelope(std::span<const std::byte> data) {
    if (data.size() < kHeaderSize) {
        throw std::runtime_error{"envelope too short"};
    }
    if (!std::equal(kMagic.begin(), kMagic.end(), data.begin())) {
        throw std::runtime_error{"bad envelope magic"};
    }
    if (static_cast<unsigned char>(data[4]) != 1) {
        throw std::runtime_error{"unsupported envelope version"};
    }
    const auto flags = static_cast<unsigned char>(data[5]);
    if (flags & ~0x03U) {
        throw std::runtime_error{"unknown envelope flags"};
    }
    envelope env;
    env.encrypted = (flags & 0x01) != 0;
    env.compressed = (flags & 0x02) != 0;
    env.plain_size = get_u64(data.data() + 8);
    if (env.plain_size > kMaxPlainSize) {
        throw std::runtime_error{"envelope plain size out of range"};
    }
    env.payload.assign(data.begin() + static_cast<std::ptrdiff_t>(kHeaderSize), data.end());
    if (env.encrypted && env.payload.size() < aead::tag_size) {
        throw std::runtime_error{"encrypted envelope payload shorter than tag"};
    }
    return env;
}

object_store::object_store(std::filesystem::path root)
    : root_(std::move(root)), tmp_dir_(root_ / "tmp") {}

void object_store::ensure_layout() {
    std::filesystem::create_directories(root_ / "objects");
    std::filesystem::create_directories(tmp_dir_);
}

void object_store::sweep_tmp() {
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(tmp_dir_, ec)) {
        std::filesystem::remove(entry.path(), ec);
    }
}

bool object_store::exists(const std::string& hex_hash) {
    return std::filesystem::exists(object_path(hex_hash));
}

std::filesystem::path object_store::object_path(const std::string& hex_hash) const {
    // Callers usually pre-validate, but path construction is the one place a
    // bad hash becomes traversal: refuse anything that is not exactly the
    // content-addressed shape.
    const bool hex = hex_hash.size() == 64 &&
                     hex_hash.find_first_not_of("0123456789abcdef") == std::string::npos;
    if (!hex) {
        throw std::runtime_error("invalid object hash");
    }
    return root_ / "objects" / hex_hash.substr(0, 2) / hex_hash.substr(2);
}

void object_store::put(const std::string& hex_hash, std::span<const std::byte> data) {
    const auto dst = object_path(hex_hash);
    if (std::filesystem::exists(dst)) {
        return; // content-addressed: the object is already correct
    }
    std::filesystem::create_directories(dst.parent_path());

    const auto tmp = tmp_dir_ / (hex_hash + "-" + random_suffix());
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        throw std::runtime_error{"cannot create tmp object file: " + tmp.string()};
    }
    try {
        write_all(fd, data);
        if (::fsync(fd) != 0) {
            throw std::runtime_error{"fsync failed on tmp object: " + tmp.string()};
        }
    } catch (...) {
        ::close(fd);
        std::filesystem::remove(tmp);
        throw;
    }
    ::close(fd);

    if (::rename(tmp.c_str(), dst.c_str()) != 0) {
        std::filesystem::remove(tmp);
        throw std::runtime_error{"rename failed for object: " + dst.string()};
    }
    fsync_dir(dst.parent_path());
}

std::vector<std::byte> object_store::get(const std::string& hex_hash) {
    const auto path = object_path(hex_hash);
    std::ifstream in{path, std::ios::binary | std::ios::ate};
    if (!in) {
        throw std::runtime_error{"object not found: " + hex_hash};
    }
    std::vector<std::byte> out;
    const auto size = in.tellg();
    if (size > 0) {
        out.resize(static_cast<std::size_t>(size));
        in.seekg(0);
        in.read(reinterpret_cast<char*>(out.data()), size);
        out.resize(static_cast<std::size_t>(in.gcount()));
    }
    return out;
}

bool object_store::erase(const std::string& hex_hash) {
    const auto path = object_path(hex_hash);
    std::error_code ec;
    const bool removed = std::filesystem::remove(path, ec);
    if (removed && !ec) {
        fsync_dir(path.parent_path());
    }
    return removed && !ec;
}

std::vector<std::string> object_store::list_objects() {
    std::vector<std::string> out;
    std::error_code ec;
    for (const auto& shard : std::filesystem::directory_iterator(root_ / "objects", ec)) {
        if (!shard.is_directory()) {
            continue;
        }
        const std::string prefix = shard.path().filename().string();
        if (prefix.size() != 2) {
            continue;
        }
        for (const auto& entry : std::filesystem::directory_iterator(shard.path(), ec)) {
            out.push_back(prefix + entry.path().filename().string());
        }
    }
    return out;
}

master_key load_or_create_master_key(const std::filesystem::path& root) {
    const auto path = root / "master.key";
    if (std::filesystem::exists(path)) {
        std::ifstream in{path, std::ios::binary};
        master_key key{};
        in.read(reinterpret_cast<char*>(key.data()), static_cast<std::streamsize>(key.size()));
        if (in.gcount() != static_cast<std::streamsize>(key.size())) {
            throw std::runtime_error{"master.key has wrong size: " + path.string()};
        }
        return key;
    }

    master_key key{};
    if (RAND_bytes(reinterpret_cast<unsigned char*>(key.data()), static_cast<int>(key.size())) !=
        1) {
        throw std::runtime_error{"RAND_bytes failed"};
    }
    const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        throw std::runtime_error{"cannot create master.key: " + path.string()};
    }
    try {
        write_all(fd, std::span<const std::byte>{key});
        if (::fsync(fd) != 0) {
            throw std::runtime_error{"fsync failed on master.key"};
        }
    } catch (...) {
        ::close(fd);
        throw;
    }
    ::close(fd);
    fsync_dir(root);
    return key;
}

} // namespace ether::store
