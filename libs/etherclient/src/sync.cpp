#include "ether/client/sync.hpp"

#include <algorithm>
#include <boost/json.hpp>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <memory>
#include <set>
#include <system_error>
#include <thread>

#include <ether/content/chunker.hpp>
#include <ether/content/compress.hpp>
#include <ether/content/hash.hpp>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace ether::client {

namespace json = boost::json;
namespace fs = std::filesystem;

namespace {

std::int64_t mtime_of(const fs::path& path) {
    const auto stamp = fs::last_write_time(path);
    return std::chrono::duration_cast<std::chrono::seconds>(stamp.time_since_epoch()).count();
}

// Race-safe form for decision points where the file may vanish between an
// existence check and this call: nullopt instead of a thrown pass abort.
std::optional<std::int64_t> try_mtime(const fs::path& path) {
    std::error_code ec;
    const auto stamp = fs::last_write_time(path, ec);
    if (ec) {
        return std::nullopt;
    }
    return std::chrono::duration_cast<std::chrono::seconds>(stamp.time_since_epoch()).count();
}

// State keys and journal names become filesystem paths. Anything that could
// escape the sync root — absolute, '..' components — or overwrite the
// engine's own state directory must never reach one.
bool safe_key(const std::string& key) {
    if (key.empty() || key.front() == '/' || key.back() == '/') {
        return false;
    }
    if (key == ".ether" || key.starts_with(".ether/") || key.ends_with("/.ether") ||
        key.find("/.ether/") != std::string::npos) {
        return false;
    }
    std::size_t start = 0;
    for (;;) {
        const auto end = key.find('/', start);
        const auto part = std::string_view{key}.substr(
            start, end == std::string::npos ? std::string::npos : end - start);
        if (part == "..") {
            return false;
        }
        if (end == std::string::npos) {
            return true;
        }
        start = end + 1;
    }
}

// True only when the path genuinely does not exist; every other stat failure
// (EACCES, EIO, a mount that went away) is an abort, not a deletion.
bool really_missing(const fs::path& path, std::error_code& ec) {
    const auto st = fs::status(path, ec);
    if (ec == std::errc::no_such_file_or_directory) {
        ec.clear();
        return true;
    }
    if (ec) {
        return false;
    }
    return st.type() == fs::file_type::not_found;
}

} // namespace

// Cut → enqueue → (workers: probe batch → batch-upload) → commit pipeline.
// Each worker owns a sibling connection, so the fsync-bound server overlaps
// work across them. Every batch is probed before upload: a re-run after a
// cancelled pass re-uploads only the chunks the server actually lacks.
class chunk_uploader {
  public:
    chunk_uploader(api_client& main, int connections) {
        const auto count = static_cast<std::size_t>(std::clamp(connections, 1, 16));
        clients_.reserve(count);
        for (std::size_t i = 0; i < count; ++i) {
            clients_.push_back(main.sibling());
        }
        for (std::size_t i = 0; i < clients_.size(); ++i) {
            workers_.emplace_back([this, i] { worker_loop(clients_[i]); });
        }
    }

    ~chunk_uploader() {
        {
            std::lock_guard lock{m_};
            stopping_ = true;
        }
        cv_.notify_all();
        for (auto& worker : workers_) {
            worker.join();
        }
    }

    chunk_uploader(const chunk_uploader&) = delete;
    chunk_uploader& operator=(const chunk_uploader&) = delete;

    // Per-pass reset: counters and completion knowledge flow to the caller.
    // File ids restart at zero every pass, so nothing from an aborted pass
    // (exception mid-walk) may survive: queued chunks of a dead pass would
    // collide with fresh ids, and their failure marks would fail new files.
    // Chunks already inside a worker's batch still upload — they are valid
    // content-addressed data, merely unreferenced.
    void reset_pass() {
        std::lock_guard lock{m_};
        uploaded_total_ = 0;
        deduped_total_ = 0;
        uploaded_hashes_.clear();
        failed_.clear();
        pending_.clear();
        queue_.clear();
        restage_.clear();
        queued_bytes_ = 0;
        first_error_.clear();
    }

    // Queues one chunk. Blocks while the in-flight plaintext cap is reached.
    void enqueue(std::uint64_t file_id, std::string hash_hex, std::vector<std::byte> chunk) {
        std::unique_lock lock{m_};
        cv_.wait(lock, [&] { return queued_bytes_ + chunk.size() <= kQueueMaxBytes; });
        queued_bytes_ += chunk.size();
        ++pending_[file_id];
        queue_.push_back(item{file_id, std::move(hash_hex), std::move(chunk)});
        lock.unlock();
        cv_.notify_all();
    }

    // Every chunk of file_id is sent, probe or no probe. The probe only reports
    // store-wide absence: a chunk the server already holds for someone else is
    // "present", so a dedup-skipping upload never stages it for this account.
    void restage(std::uint64_t file_id) {
        std::lock_guard lock{m_};
        restage_.insert(file_id);
    }

    // nullopt while the file's chunks are still in flight; true when all
    // landed, false when any failed.
    std::optional<bool> try_complete(std::uint64_t file_id) const {
        std::lock_guard lock{m_};
        if (failed_.count(file_id) != 0) {
            return false;
        }
        return pending_.count(file_id) == 0 ? std::optional{true} : std::nullopt;
    }

    // Blocks until file_id reaches a terminal state; false on failure.
    bool wait_complete(std::uint64_t file_id) const {
        std::unique_lock lock{m_};
        cv_.wait(lock, [&] { return failed_.count(file_id) != 0 || pending_.count(file_id) == 0; });
        return failed_.count(file_id) == 0;
    }

    // Drains upload bookkeeping into the engine: hashes become known_chunks_
    // entries (so a later identical chunk skips the wire), counters land in
    // the pass stats.
    void take_uploaded(std::set<std::string>& into, std::uint64_t& uploaded,
                       std::uint64_t& deduped) {
        std::lock_guard lock{m_};
        into.merge(uploaded_hashes_);
        uploaded_hashes_.clear();
        uploaded += uploaded_total_;
        deduped += deduped_total_;
        uploaded_total_ = 0;
        deduped_total_ = 0;
    }

    [[nodiscard]] std::string first_error() const {
        std::lock_guard lock{m_};
        return first_error_;
    }

    // Per-pass barrier: waits until every queued chunk is uploaded and
    // settled. pending_ is the ground truth — an item popped into a worker's
    // batch has left the queue but is not done until its batch settles.
    // Workers keep running for the next pass.
    void finish() {
        std::unique_lock lock{m_};
        done_cv_.wait(lock,
                      [&] { return queue_.empty() && inflight_batches_ == 0 && pending_.empty(); });
    }

  private:
    struct item {
        std::uint64_t file;
        std::string hash;
        std::vector<std::byte> plain;
    };
    struct batch_item {
        std::uint64_t file;
        std::string hash;
        std::vector<std::byte> payload;
    };

    void worker_loop(api_client& api) {
        std::vector<batch_item> batch;
        std::uint64_t batch_bytes = 0;
        for (;;) {
            item it;
            {
                std::unique_lock lock{m_};
                cv_.wait(lock, [&] { return !queue_.empty() || stopping_; });
                if (queue_.empty()) {
                    break; // stopping_ and fully drained: flush the tail, exit
                }
                it = std::move(queue_.front());
                queue_.pop_front();
                queued_bytes_ -= it.plain.size();
            }
            cv_.notify_all(); // release enqueue cap waiters
            batch.push_back(
                batch_item{it.file, std::move(it.hash), store::zstd_compress(it.plain, 3)});
            batch_bytes += batch.back().payload.size();
            bool flush = false;
            {
                std::lock_guard lock{m_};
                flush = queue_.empty() || batch.size() >= kBatchMaxItems ||
                        batch_bytes >= kBatchMaxBytes;
            }
            if (flush) {
                {
                    std::lock_guard lock{m_};
                    ++inflight_batches_;
                }
                flush_batch(api, batch);
                batch.clear();
                batch_bytes = 0;
                {
                    std::lock_guard lock{m_};
                    --inflight_batches_;
                    done_cv_.notify_all();
                }
            }
        }
    }

    void flush_batch(api_client& api, std::vector<batch_item>& batch) {
        if (batch.empty()) {
            return;
        }
        std::vector<std::string> hashes;
        hashes.reserve(batch.size());
        for (const auto& entry : batch) {
            hashes.push_back(entry.hash);
        }
        std::set<std::uint64_t> restage;
        {
            std::lock_guard lock{m_};
            restage = restage_;
        }
        try {
            const auto missing = api.missing_chunks(hashes);
            const std::set<std::string> wanted{missing.begin(), missing.end()};
            std::vector<std::pair<std::string, std::vector<std::byte>>> upload;
            std::uint64_t uploaded = 0;
            std::uint64_t deduped = 0;
            for (auto& entry : batch) {
                if (restage.count(entry.file) != 0 || wanted.count(entry.hash) != 0) {
                    upload.emplace_back(entry.hash, std::move(entry.payload));
                    ++uploaded;
                } else {
                    ++deduped;
                }
            }
            if (!upload.empty()) {
                api.put_chunks_batch(upload);
            }
            std::lock_guard lock{m_};
            uploaded_total_ += uploaded;
            deduped_total_ += deduped;
            for (const auto& hash : hashes) {
                uploaded_hashes_.insert(std::move(hash));
            }
            for (const auto& entry : batch) {
                settle_locked(entry.file);
            }
            cv_.notify_all();
        } catch (const std::exception& err) {
            std::lock_guard lock{m_};
            if (first_error_.empty()) {
                first_error_ = err.what();
            }
            for (const auto& entry : batch) {
                failed_.insert(entry.file);
                pending_.erase(entry.file);
            }
            cv_.notify_all();
        }
    }

    // One fewer outstanding chunk for file_id; wakes the waiter at zero.
    void settle_locked(std::uint64_t file_id) {
        const auto it = pending_.find(file_id);
        if (it == pending_.end()) {
            return;
        }
        if (--it->second == 0) {
            pending_.erase(it);
            cv_.notify_all();
            done_cv_.notify_all();
        }
    }

    static constexpr std::size_t kBatchMaxItems = 64;
    static constexpr std::uint64_t kBatchMaxBytes = 4 * 1024 * 1024;
    static constexpr std::uint64_t kQueueMaxBytes = 64 * 1024 * 1024;

    mutable std::mutex m_;
    mutable std::condition_variable cv_;
    std::condition_variable done_cv_;
    std::deque<item> queue_;
    std::uint64_t queued_bytes_{0};
    std::size_t inflight_batches_{0};
    std::map<std::uint64_t, std::size_t> pending_;
    std::set<std::uint64_t> failed_;
    std::set<std::uint64_t> restage_; // file ids whose chunks skip the probe
    std::set<std::string> uploaded_hashes_;
    std::uint64_t uploaded_total_{0};
    std::uint64_t deduped_total_{0};
    std::string first_error_;
    bool stopping_{false};
    std::vector<api_client> clients_;
    std::vector<std::thread> workers_;
};
// Stable per-folder key: weakly canonical, UTF-8 — one folder must derive
// one state dir across tray/ctl spellings, and UTF-8 keeps non-ASCII names
// distinct where path::string() folds them to '?' on Windows. ASCII folds
// only on case-insensitive namespaces, never Linux (distinct folders there).
std::string normalized_root_key(const std::filesystem::path& root) {
    std::error_code ec;
    std::filesystem::path norm = std::filesystem::weakly_canonical(root, ec);
    if (ec) {
        norm = root;
    }
    const auto u8 = norm.lexically_normal().generic_u8string();
    std::string flat{reinterpret_cast<const char*>(u8.data()), u8.size()};
    while (!flat.empty() && flat.back() == '/') {
        flat.pop_back();
    }
#if defined(_WIN32) || defined(__APPLE__)
    for (auto& c : flat) {
        if (c >= 'A' && c <= 'Z') {
            c += 'a' - 'A';
        }
    }
#endif
    return flat;
}

std::filesystem::path state_dir_for(const std::filesystem::path& root) {
    std::filesystem::path base;
#if defined(_WIN32)
    if (const char* appdata = std::getenv("APPDATA"); appdata != nullptr && *appdata != '\0') {
        base = std::filesystem::path{appdata} / "ether" / "sync";
    }
#else
    if (const char* xdg = std::getenv("XDG_STATE_HOME"); xdg != nullptr && *xdg != '\0') {
        base = std::filesystem::path{xdg} / "ether" / "sync";
    } else if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') {
        base = std::filesystem::path{home} / ".local" / "state" / "ether" / "sync";
    }
#endif
    if (base.empty()) {
        return {};
    }
    // Collision-resistant key: 64 bits of BLAKE3 over the normalized path.
    ether::store::hasher h;
    h.update(ether::store::as_bytes(normalized_root_key(root)));
    return base / ether::store::to_hex(h.finish()).substr(0, 16);
}

// Registers root -> state-dir in the index beside the state dirs so the
// hashed directories stay findable by hand. Best effort: a missing, corrupt
// or unwritable index never breaks a sync.
void update_state_index(const std::filesystem::path& root, const std::filesystem::path& meta_dir) {
    // The read-modify-write is locked (POSIX only; Windows tolerates the
    // race) so engines constructed at once — tray plus a sync timer —
    // cannot drop each other's mapping.
    const std::filesystem::path index = meta_dir.parent_path() / "index.json";
    const auto dir_name = meta_dir.filename().string();
    const auto root_key = normalized_root_key(root);
#if !defined(_WIN32)
    const std::filesystem::path lock_path = meta_dir.parent_path() / "index.lock";
    const int lock_fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR, 0600);
    if (lock_fd >= 0) {
        flock(lock_fd, LOCK_EX); // held for the few lines of the rewrite
    }
    try {
#endif
        json::object map;
        std::ifstream in{index};
        if (in) {
            try {
                auto parsed = json::parse(std::string{std::istreambuf_iterator<char>{in},
                                                      std::istreambuf_iterator<char>{}});
                if (parsed.is_object()) {
                    map = parsed.as_object();
                }
            } catch (const std::exception&) {
                // A corrupt index is the index's problem: start it over.
            }
        }
        map.insert_or_assign(root_key, json::value{dir_name});
        std::ofstream out{index, std::ios::trunc};
        out << json::serialize(map);
#if !defined(_WIN32)
    } catch (...) {
        // Swallowed by contract — the unlock below must still run.
    }
    if (lock_fd >= 0) {
        flock(lock_fd, LOCK_UN);
        ::close(lock_fd);
    }
#endif
}

sync_engine::sync_engine(api_client& api, options opts)
    : api_(api), opts_(std::move(opts)),
      meta_dir_(opts_.state_dir.empty() ? state_dir_for(opts_.root) : opts_.state_dir) {
    // Auto-creating a missing root is fine on a fresh bind; auto-creating it
    // on an UNMOUNTED mount point silently mirrors the whole space onto the
    // system disk. Refuse when the parent is gone too.
    std::error_code ec;
    if (!fs::exists(opts_.root, ec) || ec) {
        if (!fs::exists(opts_.root.parent_path(), ec) || ec) {
            throw std::runtime_error("sync root parent missing — is the volume mounted? " +
                                     opts_.root.parent_path().string());
        }
        fs::create_directory(opts_.root, ec);
        if (ec) {
            throw std::runtime_error("cannot create sync root: " + ec.message());
        }
    }
    if (meta_dir_.empty()) {
        // No HOME/XDG on this box (a headless service user, say): the only
        // workable spot left is the folder itself.
        meta_dir_ = opts_.root / ".ether";
    }
    fs::create_directories(meta_dir_, ec);
    // The index describes the shared hashed layout only: in the in-folder
    // fallback, index.json would land inside the synced folder as content.
    if (const fs::path derived = state_dir_for(opts_.root);
        !derived.empty() && meta_dir_ == derived) {
        update_state_index(opts_.root, meta_dir_);
    }
    uploader_ = std::make_unique<chunk_uploader>(api_, opts_.upload_connections);
    load_state();
}

sync_engine::~sync_engine() = default;

std::string sync_engine::rel_key(const fs::path& root, const fs::path& p) {
    std::error_code ec;
    return fs::relative(p, root, ec).generic_string();
}

std::string sync_engine::read_text(const fs::path& path) const {
    std::ifstream in{path, std::ios::binary};
    return {std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
}

void sync_engine::write_text(const fs::path& path, const std::string& text) const {
    // Temp + rename so a crash mid-write leaves the previous state intact,
    // fsync'd first: a crash after the rename would otherwise leave an
    // unflushed file that silently resets the journal cursor.
    const fs::path tmp =
        path.parent_path() /
        ("." + path.filename().string() + ".tmp-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    {
        std::ofstream out{tmp, std::ios::binary | std::ios::trunc};
        out << text;
        out.flush();
        if (!out) {
            std::error_code ec;
            fs::remove(tmp, ec);
            throw std::runtime_error("cannot write " + path.string());
        }
    }
#if defined(_WIN32)
    if (const int fd = ::_wopen(tmp.c_str(), _O_RDWR); fd >= 0) {
        ::_commit(fd);
        ::_close(fd);
    }
#else
    if (const int fd = ::open(tmp.c_str(), O_RDONLY); fd >= 0) {
        ::fsync(fd);
        ::close(fd);
    }
#endif
    std::error_code ec;
    fs::rename(tmp, path, ec);
    if (ec) {
        std::error_code ignore;
        fs::remove(tmp, ignore);
        throw std::runtime_error("cannot replace " + path.string() + ": " + ec.message());
    }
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
                if (!value.is_object() || !safe_key(key)) {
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

void sync_engine::upload_file_chunks(const fs::path& path, std::vector<manifest_chunk>& manifest,
                                     std::uint64_t upload_id) {
    std::ifstream in{path, std::ios::binary};
    if (!in) {
        throw std::runtime_error("cannot open " + path.string());
    }
    store::chunker cutter{{opts_.chunk_min, opts_.chunk_avg, opts_.chunk_max}};
    std::vector<std::byte> buffer(256 * 1024);
    std::uint64_t offset = 0;
    const auto queue_one = [&](std::vector<std::byte>& chunk) {
        const std::string hash_hex = store::hash_hex(chunk);
        // Capture the size before a possible move: the manifest entry must
        // describe the chunk even when its bytes are handed to the uploader.
        const std::uint64_t chunk_size = chunk.size();
        // known_chunks_ hits skip the wire; everything else is queued and its
        // hash recorded at completion (take_uploaded), so a failed upload
        // cannot poison later passes — a stale entry surfaces as a 412 on
        // commit, which re-uploads and retries.
        if (known_chunks_.count(hash_hex) != 0) {
            ++last_.deduped_chunks;
        } else {
            uploader_->enqueue(upload_id, hash_hex, std::move(chunk));
        }
        manifest.push_back(
            manifest_chunk{.hash_hex = hash_hex, .size = chunk_size, .offset = offset});
        offset += chunk_size;
    };
    while (in) {
        in.read(reinterpret_cast<char*>(buffer.data()),
                static_cast<std::streamsize>(buffer.size()));
        const std::size_t got = static_cast<std::size_t>(in.gcount());
        if (got == 0) {
            break;
        }
        for (auto& chunk : cutter.consume({buffer.data(), got})) {
            queue_one(chunk);
        }
    }
    for (auto& chunk : cutter.flush()) {
        queue_one(chunk);
    }
}

// A symlink anywhere in the path would divert the write outside the root;
// refuse rather than follow.
bool sync_engine::remote_writable(const fs::path& path, stats& out) const {
    fs::path cursor = opts_.root;
    std::error_code ec;
    for (const auto& part : fs::relative(path, opts_.root, ec)) {
        cursor /= part;
        if (fs::is_symlink(fs::symlink_status(cursor, ec))) {
            out.errors.push_back("refusing to write through symlink: " +
                                 rel_key(opts_.root, cursor));
            return false;
        }
    }
    return true;
}

void sync_engine::download_file(const std::string& node_id, const fs::path& path,
                                std::uint64_t size) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    // A stale symlink at the target would divert the write out of the root.
    if (fs::is_symlink(fs::symlink_status(path, ec))) {
        fs::remove(path, ec);
    }
    // Temp + rename with the stream state checked: a full disk must not
    // truncate the existing file into a silent zero-byte "new version". The
    // body streams straight into the temp file, never through whole-file RAM.
    const fs::path tmp =
        path.parent_path() /
        (".ether-tmp-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    {
        std::ofstream out{tmp, std::ios::binary | std::ios::trunc};
        api_.download_to(node_id, [&](std::span<const std::byte> chunk) {
            out.write(reinterpret_cast<const char*>(chunk.data()),
                      static_cast<std::streamsize>(chunk.size()));
            return static_cast<bool>(out);
        });
        out.flush();
        if (!out) {
            std::error_code ignore;
            fs::remove(tmp, ignore);
            throw std::runtime_error("write failed for " + path.string());
        }
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        std::error_code ignore;
        fs::remove(tmp, ignore);
        throw std::runtime_error("cannot replace " + path.string() + ": " + ec.message());
    }
    last_.pulled_files += 1;
    last_.pulled_bytes += size;
    notify_progress();
}

void sync_engine::push_local(state_map& state) {
    // Pre-order walk: parents are committed before their children.
    std::vector<fs::path> stack;
    std::error_code ec;
    for (fs::recursive_directory_iterator
             it{opts_.root, fs::directory_options::skip_permission_denied, ec},
         end;
         it != end; it.increment(ec)) {
        // Symlinks are never followed: a symlinked file would upload its
        // target's content, a symlinked dir could loop or leave the root.
        if (it->symlink_status(ec).type() == fs::file_type::symlink) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_directory() && it->path().filename() == ".ether") {
            it.disable_recursion_pending();
            continue;
        }
        stack.push_back(it->path());
    }
    if (ec) {
        throw std::runtime_error("scan failed: " + ec.message());
    }

    // Chunk uploads run on sibling-connection workers; file commits wait in
    // walk order until their chunks have landed. state.json is saved as the
    // commits drain, so a cancelled pass loses at most the last few files —
    // the server already holds every committed one.
    struct pending_commit {
        std::uint64_t upload_id{0};
        std::string key;
        fs::path path;
        std::string name;
        std::optional<std::string> parent;
        bool had_prior{false};
        std::string prior_node_id;
        std::string prior_version_id;
        std::uint64_t size{0};
        std::int64_t mtime{0};
        std::vector<manifest_chunk> manifest;
    };
    std::deque<pending_commit> pending;
    std::uint64_t next_upload_id = 0;
    std::uint64_t unsaved_commits = 0;

    const auto commit_upload = [&](pending_commit& rec) {
        commit_outcome outcome;
        for (int attempt = 0; attempt < 2; ++attempt) {
            try {
                if (rec.had_prior) {
                    outcome = api_.new_version(rec.prior_node_id, rec.prior_version_id,
                                               rec.manifest, rec.size);
                } else {
                    outcome = api_.create_file(opts_.space_id, rec.parent, rec.name, rec.manifest,
                                               rec.size);
                }
                break;
            } catch (const client_error& err) {
                if (err.status() == 412 && attempt == 0) {
                    // The cached chunk set lied — the server collected some
                    // of those chunks, or never staged them for this account
                    // (another user's dedup hit). Re-upload what this pass
                    // skipped, probe or no probe, and retry once.
                    for (const auto& c : rec.manifest) {
                        known_chunks_.erase(c.hash_hex);
                    }
                    rec.manifest.clear();
                    uploader_->restage(next_upload_id);
                    upload_file_chunks(rec.path, rec.manifest, next_upload_id);
                    if (!uploader_->wait_complete(next_upload_id)) {
                        throw std::runtime_error("chunk re-upload failed: " +
                                                 uploader_->first_error());
                    }
                    // The re-cut may total differently if the file changed
                    // since the walk; the commit validates sum == declared.
                    rec.size = rec.manifest.empty()
                                   ? 0
                                   : rec.manifest.back().offset + rec.manifest.back().size;
                    ++next_upload_id;
                    continue;
                }
                if ((err.status() == 409 || err.status() == 500) && !rec.had_prior) {
                    // Name collision with a node this engine never saw
                    // (server-side conflict copies, another device's
                    // create): adopt the existing node instead of failing
                    // this file forever.
                    for (const auto& child : api_.list_children(opts_.space_id, rec.parent)) {
                        if (!child.is_dir && child.name == rec.name) {
                            outcome =
                                api_.new_version(child.id, child.current_version_id.value_or(""),
                                                 rec.manifest, rec.size);
                            break;
                        }
                    }
                    if (outcome.node.id.empty()) {
                        throw;
                    }
                    break;
                }
                throw;
            }
        }
        state[rec.key] = file_state{.node_id = outcome.node.id,
                                    .version_id = outcome.version_id,
                                    .size = rec.size,
                                    .mtime = rec.mtime};
        last_.pushed_files += 1;
        last_.pushed_bytes += rec.size;
        notify_progress();
    };

    // Commits files whose chunks have all landed, in walk order. block=true
    // waits for the front file instead of returning while it is in flight.
    const auto pump = [&](bool block) {
        for (;;) {
            if (pending.empty()) {
                return;
            }
            uploader_->take_uploaded(known_chunks_, last_.uploaded_chunks, last_.deduped_chunks);
            const auto done = uploader_->try_complete(pending.front().upload_id);
            if (!done) {
                if (!block) {
                    return;
                }
                uploader_->wait_complete(pending.front().upload_id);
                continue;
            }
            pending_commit rec = std::move(pending.front());
            pending.pop_front();
            try {
                if (*done) {
                    commit_upload(rec);
                } else {
                    last_.errors.push_back("push " + rec.key +
                                           ": chunk upload failed: " + uploader_->first_error());
                }
            } catch (const std::exception& err) {
                // One bad item must not wedge the whole binding: report it
                // and keep the pass moving.
                last_.errors.push_back("push " + rec.key + ": " + err.what());
            }
            if (++unsaved_commits >= 64) {
                save_state();
                unsaved_commits = 0;
            }
        }
    };

    for (const auto& path : stack) {
        const std::string key = rel_key(opts_.root, path);
        try {
            std::error_code attr_ec;
            const auto st = fs::symlink_status(path, attr_ec);
            const bool is_dir = st.type() == fs::file_type::directory;
            auto prior = state.find(key);

            // File replaced by dir (or vice versa): the stale entry would
            // create children under a file node — trash the old node first.
            if (prior != state.end() && prior->second.is_dir != is_dir) {
                if (!prior->second.node_id.empty()) {
                    try {
                        api_.trash(prior->second.node_id);
                    } catch (const std::exception&) {
                        // already trashed elsewhere is fine
                    }
                }
                state.erase(prior);
                prior = state.end();
            }

            if (is_dir) {
                if (prior == state.end()) {
                    const std::string parent_key = rel_key(opts_.root, path.parent_path());
                    const std::optional<std::string> parent =
                        parent_key == "." ? std::nullopt
                                          : std::optional{state.at(parent_key).node_id};
                    try {
                        const auto node =
                            api_.mkdir(opts_.space_id, parent, path.filename().string());
                        state[key] =
                            file_state{.node_id = node.id, .version_id = {}, .is_dir = true};
                    } catch (const client_error& err) {
                        if (err.status() != 409) {
                            throw;
                        }
                        // Someone else created it: adopt instead of wedging.
                        for (const auto& child : api_.list_children(opts_.space_id, parent)) {
                            if (child.name == path.filename().string() && child.is_dir) {
                                state[key] = file_state{
                                    .node_id = child.id, .version_id = {}, .is_dir = true};
                                break;
                            }
                        }
                        if (state.find(key) == state.end()) {
                            throw;
                        }
                    }
                }
                continue;
            }

            if (st.type() != fs::file_type::regular) {
                continue; // sockets, fifos, device nodes: not syncable
            }
            const std::uintmax_t size = fs::file_size(path, attr_ec);
            const std::int64_t mtime = mtime_of(path);
            if (prior != state.end() && prior->second.size == size &&
                prior->second.mtime == mtime) {
                continue; // unchanged since last pass
            }
            pending_commit rec;
            rec.upload_id = next_upload_id++;
            rec.key = key;
            rec.path = path;
            rec.name = path.filename().string();
            rec.had_prior = prior != state.end() && !prior->second.node_id.empty();
            rec.prior_node_id = rec.had_prior ? prior->second.node_id : std::string{};
            rec.prior_version_id = rec.had_prior ? prior->second.version_id : std::string{};
            const std::string parent_key = rel_key(opts_.root, path.parent_path());
            rec.parent =
                parent_key == "." ? std::nullopt : std::optional{state.at(parent_key).node_id};
            rec.size = static_cast<std::uint64_t>(size);
            rec.mtime = mtime;
            upload_file_chunks(path, rec.manifest, rec.upload_id);
            pending.push_back(std::move(rec));
            pump(false);
        } catch (const std::exception& err) {
            // One bad item must not wedge the whole binding: report it and
            // keep the pass moving.
            last_.errors.push_back("push " + key + ": " + err.what());
        }
    }

    // Walk done: flush the workers, then commit everything still pending.
    uploader_->finish();
    pump(true);

    // Locally vanished entries are trashed server-side (soft delete). Only a
    // genuine ENOENT counts — every other stat failure aborts the pass,
    // because "cannot stat" has historically trashed live data.
    std::vector<std::string> vanished;
    for (const auto& [key, entry] : state) {
        std::error_code sec;
        if (really_missing(opts_.root / fs::path{key}, sec)) {
            vanished.push_back(key);
        } else if (sec) {
            throw std::runtime_error("cannot stat " + key + ": " + sec.message());
        }
    }
    // Guard against propagating a catastrophe: a vanished root or a wiped
    // folder must stop for a human, not trash the space everywhere.
    const std::size_t limit = std::max<std::size_t>(50, state.size() / 2);
    if (vanished.size() > limit) {
        throw std::runtime_error(std::to_string(vanished.size()) +
                                 " tracked items vanished at once — refusing to trash them "
                                 "(check the folder's mount and permissions)");
    }
    // Parents before children; trashing a folder covers its subtree.
    std::sort(vanished.begin(), vanished.end(), [](const std::string& a, const std::string& b) {
        return std::count(a.begin(), a.end(), '/') < std::count(b.begin(), b.end(), '/');
    });
    for (const auto& key : vanished) {
        if (!state.contains(key)) {
            continue; // already covered by a trashed folder above it
        }
        const auto entry = state.at(key);
        if (!entry.node_id.empty()) {
            try {
                api_.trash(entry.node_id);
                last_.deleted += 1;
                notify_progress();
            } catch (const std::exception&) {
                // already trashed elsewhere: fine
            }
        }
        if (entry.is_dir) {
            const std::string prefix = key + "/";
            std::erase_if(state,
                          [&prefix](const auto& item) { return item.first.starts_with(prefix); });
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
        if (!safe_key(key)) {
            // A crafted or foreign name (.ether/, .., absolute) never
            // touches disk; the cursor still moves past it.
            if (change.seq > cursor_) {
                cursor_ = change.seq;
            }
            continue;
        }
        const fs::path path = opts_.root / fs::path{key};

        // Every branch below touches the filesystem: refuse symlinked
        // components rather than divert writes or deletes outside the root.
        if (!remote_writable(path, last_)) {
            if (change.seq > cursor_) {
                cursor_ = change.seq;
            }
            continue;
        }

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
            const auto local_mtime = try_mtime(path);
            if (prior == state.end() && local_mtime.has_value()) {
                // Unknown local file wins over a remote commit for the same
                // name: it was never uploaded, so overwriting it here would
                // destroy data the delta path never saw. Record the mapping;
                // the push pass adopts or conflicts it properly.
                std::error_code ec;
                state[key] = file_state{.node_id = change.node_id,
                                        .version_id = change.version_id.value_or(""),
                                        .is_dir = false,
                                        .size = fs::file_size(path, ec),
                                        .mtime = *local_mtime};
                where[change.node_id] = key;
            } else if (prior != state.end() && local_mtime.has_value() &&
                       prior->second.mtime != *local_mtime) {
                // Local edits race the remote change: the next push pass
                // resolves it; do not clobber, just record the version.
                state[key] = file_state{.node_id = change.node_id,
                                        .version_id = change.version_id.value_or(""),
                                        .size = prior->second.size,
                                        .mtime = prior->second.mtime};
            } else if (!remote_writable(path, last_)) {
                // refused through symlink: recorded in errors
            } else {
                download_file(change.node_id, path, static_cast<std::uint64_t>(change.size));
                state[key] = file_state{.node_id = change.node_id,
                                        .version_id = change.version_id.value_or(""),
                                        .size = static_cast<std::uintmax_t>(change.size),
                                        .mtime = mtime_of(path)};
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
                if (ec) {
                    // Advancing state past a failed rename strands the file;
                    // the full walk reconciles both sides instead.
                    last_.errors.push_back("pull " + key + ": rename failed: " + ec.message());
                    return false;
                }
            }
            auto node = state.extract(old->second);
            node.key() = key;
            state.insert(std::move(node));
            where[change.node_id] = key;
        } else if (change.kind == "trashed" || change.kind == "purged") {
            std::error_code ec;
            if (change.is_dir) {
                fs::remove_all(path, ec);
                // The server trashes only the folder row; erase the whole
                // subtree from state so the next push does not "discover"
                // every descendant as vanished and trash it again (which
                // is also what makes a restored folder come back empty).
                const std::string prefix = key + "/";
                std::erase_if(
                    state, [&prefix](const auto& item) { return item.first.starts_with(prefix); });
                // journal events for the descendants still arrive; forget
                // their node ids so they resolve nowhere.
                for (const auto& [nid, k] : where) {
                    if (k.starts_with(prefix)) {
                        where.erase(nid);
                    }
                }
            } else {
                fs::remove(path, ec);
            }
            state.erase(key);
            where.erase(change.node_id);
            last_.deleted += 1;
            notify_progress();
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
        // The server accepts ".ether" as a name: a remote folder of that
        // name would overwrite the engine's own state file on pull.
        if (node.name == ".ether") {
            continue;
        }
        const fs::path path = dir / node.name;
        const std::string key = rel_key(opts_.root, path);
        if (!safe_key(key)) {
            continue;
        }
        const auto prior = state.find(key);
        seen_keys.insert(key);

        if (node.is_dir) {
            // A planted symlink must not divert the pull outside the root.
            if (!remote_writable(path, last_)) {
                continue;
            }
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
            if (!remote_writable(path, last_)) {
                continue;
            }
            download_file(node.id, path, static_cast<std::uint64_t>(node.size));
            state[key] = file_state{.node_id = node.id,
                                    .version_id = node.current_version_id.value_or(""),
                                    .size = static_cast<std::uintmax_t>(node.size),
                                    .mtime = mtime_of(path)};
        } else if (!unchanged && prior != state.end() && prior->second.mtime == try_mtime(path)) {
            // remote moved ahead and the local copy is untouched: take remote
            if (!remote_writable(path, last_)) {
                continue;
            }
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
        if (!safe_key(key) || seen_keys.count(key) != 0) {
            continue;
        }
        const fs::path path = opts_.root / fs::path{key};
        std::error_code ec;
        bool unmodified;
        if (really_missing(path, ec)) {
            unmodified = true;
        } else if (ec) {
            throw std::runtime_error("cannot stat " + key + ": " + ec.message());
        } else {
            const auto local_mtime = try_mtime(path);
            unmodified = local_mtime.has_value() && entry.size == fs::file_size(path, ec) &&
                         entry.mtime == *local_mtime;
        }
        if (entry.is_dir) {
            // remove only when nothing inside is locally modified
            bool dirty = false;
            for (const auto& [inner_key, inner] : state) {
                if (inner_key.rfind(key + "/", 0) == 0) {
                    const auto im = try_mtime(opts_.root / fs::path{inner_key});
                    if (!im.has_value() || *im != inner.mtime) {
                        dirty = true;
                        break;
                    }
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
        notify_progress();
    }
}

sync_engine::stats sync_engine::sync_once() {
    last_ = stats{};
    uploader_->reset_pass();
    if (opts_.direction != sync_direction::pull) {
        push_local(state_);
        save_state();
    }
    if (opts_.direction != sync_direction::push) {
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
    }
    save_state();
    notify_progress();
    return last_;
}

void sync_engine::notify_progress() {
    if (opts_.on_progress) {
        opts_.on_progress(last_);
    }
}

} // namespace ether::client
