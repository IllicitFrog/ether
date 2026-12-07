#include "ether/client/sync.hpp"

#include <boost/json.hpp>
#include <chrono>
#include <fstream>
#include <system_error>

#include <ether/content/chunker.hpp>
#include <ether/content/compress.hpp>
#include <ether/content/hash.hpp>

namespace ether::client {

namespace json = boost::json;
namespace fs = std::filesystem;

namespace {

std::int64_t mtime_of(const fs::path& path) {
    const auto stamp = fs::last_write_time(path);
    return std::chrono::duration_cast<std::chrono::seconds>(stamp.time_since_epoch()).count();
}

} // namespace

sync_engine::sync_engine(api_client& api, options opts)
    : api_(api), opts_(std::move(opts)), meta_dir_(opts_.root / ".ether") {
    std::error_code ec;
    fs::create_directories(meta_dir_, ec);
    load_state();
}

std::string sync_engine::rel_key(const fs::path& root, const fs::path& p) {
    std::error_code ec;
    return fs::relative(p, root, ec).generic_string();
}

std::string sync_engine::read_text(const fs::path& path) const {
    std::ifstream in{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

void sync_engine::write_text(const fs::path& path, const std::string& text) const {
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    out << text;
}

void sync_engine::load_state() {
    const fs::path file = meta_dir_ / "state.json";
    std::error_code ec;
    if (!fs::is_regular_file(file, ec)) {
        return;
    }
    try {
        const auto doc = json::parse(read_text(file)).as_object();
        if (const auto* cur = doc.find("cursor"); cur != doc.end() && cur->value().is_int64()) {
            cursor_ = cur->value().as_int64();
        }
        if (const auto* chunks = doc.find("chunks");
            chunks != doc.end() && chunks->value().is_array()) {
            for (const auto& hash : chunks->value().as_array()) {
                if (hash.is_string()) {
                    known_chunks_.insert(std::string{hash.as_string()});
                }
            }
        }
        if (const auto* nodes = doc.find("nodes");
            nodes != doc.end() && nodes->value().is_object()) {
            for (const auto& [key, value] : nodes->value().as_object()) {
                if (!value.is_object()) {
                    continue;
                }
                const auto& obj = value.as_object();
                file_state entry;
                if (const auto* id = obj.find("id"); id != obj.end() && id->value().is_string()) {
                    entry.node_id = std::string{id->value().as_string()};
                }
                if (const auto* vid = obj.find("vid");
                    vid != obj.end() && vid->value().is_string()) {
                    entry.version_id = std::string{vid->value().as_string()};
                }
                if (const auto* dir = obj.find("dir"); dir != obj.end() && dir->value().is_bool()) {
                    entry.is_dir = dir->value().as_bool();
                }
                if (const auto* size = obj.find("size");
                    size != obj.end() && size->value().is_int64()) {
                    entry.size = static_cast<std::uintmax_t>(size->value().as_int64());
                }
                if (const auto* mtime = obj.find("mtime");
                    mtime != obj.end() && mtime->value().is_int64()) {
                    entry.mtime = mtime->value().as_int64();
                }
                state_.emplace(std::string{key}, std::move(entry));
            }
        }
    } catch (const std::exception&) {
        // Corrupt state: start over rather than refuse to sync.
        state_.clear();
        cursor_ = 0;
    }
}

void sync_engine::save_state() const {
    json::object doc{{"cursor", cursor_}};
    json::array chunks;
    for (const auto& hash : known_chunks_) {
        chunks.push_back(json::string{hash});
    }
    doc["chunks"] = std::move(chunks);
    json::object nodes;
    for (const auto& [key, entry] : state_) {
        nodes[key] = json::object{{"id", entry.node_id},
                                  {"vid", entry.version_id},
                                  {"dir", entry.is_dir},
                                  {"size", static_cast<std::int64_t>(entry.size)},
                                  {"mtime", entry.mtime}};
    }
    doc["nodes"] = std::move(nodes);
    write_text(meta_dir_ / "state.json", json::serialize(doc));
}

std::vector<manifest_chunk> sync_engine::upload_file_chunks(const fs::path& path,
                                                            std::uint64_t& size_out) {
    std::ifstream in{path, std::ios::binary};
    if (!in) {
        throw std::runtime_error("cannot open " + path.string());
    }
    store::chunker cutter{{opts_.chunk_min, opts_.chunk_avg, opts_.chunk_max}};
    std::vector<manifest_chunk> manifest;
    std::vector<std::byte> buffer(256 * 1024);
    std::uint64_t offset = 0;
    const auto upload_one = [&](std::vector<std::byte>& chunk) {
        const std::string hash_hex = store::hash_hex(chunk);
        if (known_chunks_.count(hash_hex) != 0) {
            ++last_.deduped_chunks;
        } else if (api_.chunk_exists(hash_hex)) {
            known_chunks_.insert(hash_hex);
            ++last_.deduped_chunks;
        } else {
            api_.put_chunk(hash_hex, store::zstd_compress(chunk, 3));
            known_chunks_.insert(hash_hex);
            ++last_.uploaded_chunks;
        }
        manifest.push_back(
            manifest_chunk{.hash_hex = hash_hex, .size = chunk.size(), .offset = offset});
        offset += chunk.size();
    };
    while (in) {
        in.read(reinterpret_cast<char*>(buffer.data()),
                static_cast<std::streamsize>(buffer.size()));
        const std::size_t got = static_cast<std::size_t>(in.gcount());
        if (got == 0) {
            break;
        }
        for (auto& chunk : cutter.consume({buffer.data(), got})) {
            upload_one(chunk);
        }
    }
    for (auto& chunk : cutter.flush()) {
        upload_one(chunk);
    }
    size_out = offset;
    return manifest;
}

void sync_engine::download_file(const std::string& node_id, const fs::path& path,
                                std::uint64_t size) {
    const auto bytes = api_.download(node_id);
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    last_.pulled_files += 1;
    last_.pulled_bytes += size;
}

void sync_engine::push_local(state_map& state) {
    // Pre-order walk: parents are committed before their children.
    std::vector<fs::path> stack;
    std::error_code ec;
    for (fs::recursive_directory_iterator
             it{opts_.root, fs::directory_options::skip_permission_denied, ec},
         end;
         it != end; it.increment(ec)) {
        if (it->is_directory() && it->path().filename() == ".ether") {
            it.disable_recursion_pending();
            continue;
        }
        stack.push_back(it->path());
    }
    if (ec) {
        throw std::runtime_error("scan failed: " + ec.message());
    }

    for (const auto& path : stack) {
        const std::string key = rel_key(opts_.root, path);
        std::error_code attr_ec;
        const bool is_dir = fs::is_directory(path, attr_ec);
        const auto prior = state.find(key);

        if (is_dir) {
            if (prior == state.end()) {
                const std::string parent_key = rel_key(opts_.root, path.parent_path());
                const std::optional<std::string> parent =
                    parent_key == "." ? std::nullopt : std::optional{state.at(parent_key).node_id};
                const auto node = api_.mkdir(opts_.space_id, parent, path.filename().string());
                state[key] = file_state{.node_id = node.id, .version_id = {}, .is_dir = true};
            }
            continue;
        }

        if (!fs::is_regular_file(path, attr_ec)) {
            continue; // sockets, symlinks: out of scope for M5
        }
        const std::uintmax_t size = fs::file_size(path, attr_ec);
        const std::int64_t mtime = mtime_of(path);
        if (prior != state.end() && prior->second.size == size && prior->second.mtime == mtime) {
            continue; // unchanged since last pass
        }
        if (on_progress) {
            on_progress("push " + key, static_cast<std::uint64_t>(last_.pushed_bytes),
                        static_cast<std::uint64_t>(size));
        }

        std::uint64_t uploaded_size = 0;
        const auto manifest = upload_file_chunks(path, uploaded_size);
        const std::string parent_key = rel_key(opts_.root, path.parent_path());
        const std::optional<std::string> parent =
            parent_key == "." ? std::nullopt : std::optional{state.at(parent_key).node_id};

        commit_outcome outcome;
        if (prior != state.end() && !prior->second.node_id.empty()) {
            outcome = api_.new_version(prior->second.node_id, prior->second.version_id, manifest,
                                       uploaded_size);
        } else {
            outcome = api_.create_file(opts_.space_id, parent, path.filename().string(), manifest,
                                       uploaded_size);
        }
        state[key] = file_state{.node_id = outcome.node.id,
                                .version_id = outcome.version_id,
                                .size = size,
                                .mtime = mtime};
        last_.pushed_files += 1;
        last_.pushed_bytes += uploaded_size;
    }

    // Locally vanished entries are trashed server-side (soft delete).
    std::vector<std::string> vanished;
    for (const auto& [key, entry] : state) {
        if (!fs::exists(opts_.root / fs::path{key}, ec)) {
            vanished.push_back(key);
        }
    }
    for (const auto& key : vanished) {
        const auto entry = state.at(key);
        if (!entry.node_id.empty()) {
            try {
                api_.trash(entry.node_id);
                last_.deleted += 1;
            } catch (const client_error&) {
                /* already trashed elsewhere: fine */
            }
        }
        state.erase(key);
    }
}

void sync_engine::pull_remote(state_map& state, const std::string& parent_node,
                              const fs::path& dir) {
    const std::string parent_key = rel_key(opts_.root, dir);
    const auto children = api_.list_children(
        opts_.space_id,
        parent_node.empty() || parent_key == "." ? std::nullopt : std::optional{parent_node});
    std::set<std::string> seen;
    for (const auto& node : children) {
        seen.insert(node.name);
        const fs::path path = dir / node.name;
        const std::string key = rel_key(opts_.root, path);
        const auto prior = state.find(key);

        if (node.is_dir) {
            std::error_code ec;
            fs::create_directories(path, ec);
            if (prior == state.end()) {
                state[key] = file_state{.node_id = node.id, .version_id = {}, .is_dir = true};
            }
            pull_remote(state, node.id, path);
            continue;
        }

        const bool unchanged = prior != state.end() &&
                               prior->second.version_id == node.current_version_id.value_or("");
        if (!unchanged && !fs::exists(path)) {
            download_file(node.id, path, static_cast<std::uint64_t>(node.size));
            state[key] = file_state{.node_id = node.id,
                                    .version_id = node.current_version_id.value_or(""),
                                    .size = static_cast<std::uintmax_t>(node.size),
                                    .mtime = mtime_of(path)};
        } else if (!unchanged && prior != state.end() && prior->second.mtime == mtime_of(path)) {
            // remote moved ahead and the local copy is untouched: take remote
            download_file(node.id, path, static_cast<std::uint64_t>(node.size));
            state[key] = file_state{.node_id = node.id,
                                    .version_id = node.current_version_id.value_or(""),
                                    .size = static_cast<std::uintmax_t>(node.size),
                                    .mtime = mtime_of(path)};
        } else if (fs::exists(path) && prior == state.end()) {
            // unknown local file wins: the push pass will commit it next round
        }
        if (prior != state.end()) {
            prior->second.node_id = node.id;
            prior->second.version_id = node.current_version_id.value_or("");
        }
    }

    // Entries known here but gone remotely are deleted locally — unless they
    // carry unpushed local edits, which re-push next pass instead.
    const std::string prefix = parent_key == "." ? std::string{} : parent_key + "/";
    std::vector<std::string> dropped;
    for (const auto& [key, entry] : state) {
        const auto slash = key.rfind('/');
        const std::string parent_of =
            slash == std::string::npos ? std::string{"."} : key.substr(0, slash);
        if (parent_of != parent_key) {
            continue;
        }
        const std::string name = key.substr(parent_key == "." ? 0 : prefix.size());
        if (seen.count(name) != 0) {
            continue;
        }
        const fs::path path = opts_.root / fs::path{key};
        std::error_code ec;
        const bool unmodified = !fs::exists(path, ec) || (entry.size == fs::file_size(path, ec) &&
                                                          entry.mtime == mtime_of(path));
        if (entry.is_dir) {
            // remove only when nothing inside is locally modified
            bool dirty = false;
            for (const auto& [inner_key, inner] : state) {
                if (inner_key.rfind(key + "/", 0) == 0 &&
                    (!fs::exists(opts_.root / fs::path{inner_key}, ec) ||
                     inner.mtime != mtime_of(opts_.root / fs::path{inner_key}))) {
                    dirty = true;
                    break;
                }
            }
            if (dirty) {
                continue;
            }
            fs::remove_all(path, ec);
            dropped.push_back(key);
            continue;
        }
        if (unmodified) {
            fs::remove(path, ec);
            dropped.push_back(key);
        }
    }
    for (const auto& key : dropped) {
        state.erase(key);
        last_.deleted += 1;
    }
}

sync_engine::stats sync_engine::sync_once() {
    last_ = stats{};
    push_local(state_);
    pull_remote(state_, "", opts_.root);
    save_state();
    return last_;
}

} // namespace ether::client
