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
            continue; // symlinked files are skipped; symlinked dirs
                      // are followed above via is_directory
        }
        const std::uintmax_t size = fs::file_size(path, attr_ec);
        const std::int64_t mtime = mtime_of(path);
        if (prior != state.end() && prior->second.size == size && prior->second.mtime == mtime) {
            continue; // unchanged since last pass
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

bool sync_engine::pull_delta(state_map& state) {
    if (cursor_ <= 0) {
        return false; // never synced: start with the full walk
    }
    // node_id -> relative path index over the state we trust.
    std::map<std::string, std::string> where;
    for (const auto& [key, entry] : state) {
        if (!entry.node_id.empty()) {
            where.emplace(entry.node_id, key);
        }
    }
    std::vector<remote_change> batch;
    try {
        batch = api_.pull_changes(opts_.space_id, cursor_);
    } catch (const client_error&) {
        return false; // e.g. not the owner's space anymore: full walk decides
    }
    for (const auto& change : batch) {
        // Resolve the parent directory path; unknown parent = gap.
        std::string parent_key;
        if (change.parent_id.has_value()) {
            const auto parent = where.find(*change.parent_id);
            if (parent == where.end()) {
                return false;
            }
            parent_key = parent->second;
        }
        const std::string key = parent_key.empty() ? change.name : parent_key + "/" + change.name;
        const fs::path path = opts_.root / fs::path{key};

        if (change.kind == "created") {
            std::error_code ec;
            fs::create_directories(path, ec);
            state[key] = file_state{.node_id = change.node_id, .version_id = {}, .is_dir = true};
            where[change.node_id] = key;
        } else if (change.kind == "committed" || change.kind == "restored") {
            if (change.is_dir) {
                return false; // unexpected shape: full walk
            }
            const auto prior = state.find(key);
            if (prior != state.end() &&
                prior->second.version_id == change.version_id.value_or("")) {
                where[change.node_id] = key; // our own push echoing back
                if (change.seq > cursor_) {
                    cursor_ = change.seq;
                }
                continue;
            }
            // Untouched = the local file still carries the mtime we recorded;
            // that is what makes the remote version safe to take (same rule
            // as the full walk's "remote moved ahead" branch).
            const bool untouched = prior == state.end() || prior->second.mtime == mtime_of(path);
            if (!untouched && prior != state.end() && fs::exists(path)) {
                // Local edits race the remote change: the next push pass
                // resolves it; do not clobber, just record the version.
                state[key] = file_state{.node_id = change.node_id,
                                        .version_id = change.version_id.value_or(""),
                                        .size = prior->second.size,
                                        .mtime = prior->second.mtime};
            } else {
                download_file(change.node_id, path, static_cast<std::uint64_t>(change.size));
                state[key] = file_state{.node_id = change.node_id,
                                        .version_id = change.version_id.value_or(""),
                                        .size = static_cast<std::uintmax_t>(change.size),
                                        .mtime = mtime_of(path)};
                last_.pulled_files += 1;
            }
            where[change.node_id] = key;
        } else if (change.kind == "renamed" || change.kind == "moved") {
            // Directory moves rewrite many keys at once; files move cheaply.
            const auto old = where.find(change.node_id);
            if (change.is_dir || old == where.end()) {
                return false;
            }
            std::error_code ec;
            const fs::path old_path = opts_.root / fs::path{old->second};
            if (fs::exists(old_path)) {
                fs::create_directories(path.parent_path(), ec);
                fs::rename(old_path, path, ec);
            }
            auto node = state.extract(old->second);
            node.key() = key;
            state.insert(std::move(node));
            where[change.node_id] = key;
        } else if (change.kind == "trashed" || change.kind == "purged") {
            std::error_code ec;
            if (change.is_dir) {
                fs::remove_all(path, ec);
            } else {
                fs::remove(path, ec);
            }
            state.erase(key);
            where.erase(change.node_id);
            last_.deleted += 1;
        }
        if (change.seq > cursor_) {
            cursor_ = change.seq;
        }
    }
    return true;
}

void sync_engine::pull_remote(state_map& state, const std::string& parent_node, const fs::path& dir,
                              std::set<std::string>& seen_keys) {
    const std::string parent_key = rel_key(opts_.root, dir);
    const auto children = api_.list_children(
        opts_.space_id,
        parent_node.empty() || parent_key == "." ? std::nullopt : std::optional{parent_node});
    for (const auto& node : children) {
        const fs::path path = dir / node.name;
        const std::string key = rel_key(opts_.root, path);
        const auto prior = state.find(key);
        seen_keys.insert(key);

        if (node.is_dir) {
            std::error_code ec;
            fs::create_directories(path, ec);
            if (prior == state.end()) {
                state[key] = file_state{.node_id = node.id, .version_id = {}, .is_dir = true};
            }
            pull_remote(state, node.id, path, seen_keys);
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
}

// Entries known from earlier passes but absent from this pull are deleted
// locally — unless they carry unpushed local edits, which re-push next pass
// instead. One sweep over the whole state map (the per-directory form used
// to rescan it once per visited folder).
void sync_engine::reconcile_deletions(state_map& state, const std::set<std::string>& seen_keys) {
    std::vector<std::string> dropped;
    for (const auto& [key, entry] : state) {
        if (seen_keys.count(key) != 0) {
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
    if (!pull_delta(state_)) {
        // No usable cursor (first run, gap, shape we do not understand):
        // the full walk also learns the journal high-water mark.
        std::set<std::string> seen_keys;
        pull_remote(state_, "", opts_.root, seen_keys);
        reconcile_deletions(state_, seen_keys);
        const auto space = api_.list_spaces();
        for (const auto& s : space) {
            if (s.id == opts_.space_id && s.seq > cursor_) {
                cursor_ = s.seq;
            }
        }
    }
    save_state();
    return last_;
}

} // namespace ether::client
