#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <ether/client/api.hpp>

namespace ether::client {

class chunk_uploader;

// Which passes sync_once runs. Headless bindings (a systemd timer syncing a
// mirror, say) often want one-way traffic.
enum class sync_direction { both, push, pull };

// One pass of the folder agent:
//   push: new/changed local files -> FastCDC + BLAKE3 -> dedup chunk upload ->
//         manifest commit; vanished locals -> server trash; new dirs -> mkdir.
//   pull: reconcile the remote tree into the folder (download new/changed
//         remote files, materialise dirs, delete locally-unknown remote
//         entries unless they carry unpushed local edits).
// Remote deletes win only when the local copy is untouched since the last
// successful push; local edits re-push on the next pass (server keeps
// conflict copies on true races). State lives under the user's state root
// (state_dir_for) — never inside the synced folder, which may be read-only.
class sync_engine {
  public:
    struct stats {
        std::uint64_t pushed_files{0};
        std::uint64_t pushed_bytes{0};
        std::uint64_t pulled_files{0};
        std::uint64_t pulled_bytes{0};
        std::uint64_t uploaded_chunks{0};
        std::uint64_t deduped_chunks{0};
        std::uint64_t deleted{0};
        // Items skipped this pass (bad names, 409s, symlinks): reported to
        // the tray instead of wedging the binding forever.
        std::vector<std::string> errors;
    };

    struct options {
        std::filesystem::path root;
        std::string space_id;
        sync_direction direction{sync_direction::both};
        // Where state.json (+ the tmp dir) live. Empty = derived per-folder
        // under the user's state root (state_dir_for) — state never lives
        // inside the synced folder, so read-only targets work. A set value
        // is used verbatim.
        std::filesystem::path state_dir;
        // Optional live progress: fired per pushed/pulled/deleted item and
        // once at pass end with the running stats. UI-only; no-op when unset.
        std::function<void(const stats&)> on_progress{};
        // Sibling connections chunk uploads fan out across (each overlaps the
        // fsync-bound server's work). 1 = fully serial, the old behavior.
        int upload_connections{4};
        // FastCDC targets; must match what the server re-chunks for best dedup.
        std::size_t chunk_min{64 * 1024};
        std::size_t chunk_avg{128 * 1024};
        std::size_t chunk_max{512 * 1024};
    };

    sync_engine(api_client& api, options opts);
    ~sync_engine();

    // Runs one full pass; returns stats. Throws client_error/filesystem_error.
    stats sync_once();

  private:
    struct file_state {
        std::string node_id;
        std::string version_id;
        bool is_dir{false};
        std::uintmax_t size{0};
        std::int64_t mtime{0};
    };

    using state_map = std::map<std::string, file_state>; // relative posix path

    void load_state();
    void save_state() const;
    void notify_progress();

    std::string read_text(const std::filesystem::path& path) const;
    void write_text(const std::filesystem::path& path, const std::string& text) const;
    static std::string rel_key(const std::filesystem::path& root, const std::filesystem::path& p);
    bool remote_writable(const std::filesystem::path& path, stats& out) const;

    void push_local(state_map& state);
    // Delta pass over the journal; returns false when the cursor is unusable
    // (first run, gap, unfamiliar shape) and a full walk is needed instead.
    bool pull_delta(state_map& state);
    void pull_remote(state_map& state, const std::string& parent_node,
                     const std::filesystem::path& dir, std::set<std::string>& seen_keys);
    void reconcile_deletions(state_map& state, const std::set<std::string>& seen_keys);
    // Cuts the file and queues its chunks for upload; fills the manifest in
    // cut order. The upload id's terminal state is awaited by push_local's
    // commit pump.
    void upload_file_chunks(const std::filesystem::path& path,
                            std::vector<manifest_chunk>& manifest, std::uint64_t upload_id);
    void download_file(const std::string& node_id, const std::filesystem::path& path,
                       std::uint64_t size);

    api_client& api_;
    options opts_;
    std::filesystem::path meta_dir_;
    stats last_{};
    std::int64_t cursor_{0}; // last applied journal seq (0 = full walk)
    state_map state_;
    std::set<std::string> known_chunks_; // hashes this folder already pushed
    std::unique_ptr<chunk_uploader> uploader_;
};

// The state directory the engine derives for a synced folder:
//   $XDG_STATE_HOME/ether/sync/<hash>  (else $HOME/.local/state/...)
//   %APPDATA%\ether\sync\<hash>       on Windows
// <hash> keys a folder across all its spellings: BLAKE3 over the
// weakly-canonical UTF-8 path (ASCII case-folded on Windows/macOS).
// Empty string when no home can be determined. Pure — creates nothing.
std::filesystem::path state_dir_for(const std::filesystem::path& root);

} // namespace ether::client
