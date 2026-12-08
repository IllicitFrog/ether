#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace ether::plugin {

// Result a plugin's on_commit hook produced for a file.
struct commit_hook_result {
    std::string taken_at; // EXIF "YYYY-MM-DD HH:MM:SS" or empty
    std::optional<double> lat;
    std::optional<double> lon;
    std::string make;
    std::string model;
    int width{0};
    int height{0};
};

struct loaded_plugin {
    std::string kind; // space kind this plugin provides ("files" is builtin)
    std::string name; // display name
    std::string path; // bundle script path
};

// Loads plugin bundles (one guarded scrii engine per bundle) from a root
// directory shaped as <root>/<kind>/plugin.scr. Each bundle assigns a
// top-level `plugin` object {kind, name, version} and may define hooks:
//   fn on_commit(event) -> meta or nil
// The host registers native services (image_meta, thumbnail) into every
// engine before the bundle runs. Engines are sandboxed: budgets, no stdlib.
class manager {
  public:
    explicit manager(const std::filesystem::path& root);
    ~manager();

    manager(const manager&) = delete;
    manager& operator=(const manager&) = delete;

    // Scans the root; returns the bundles that failed to load with reasons.
    std::vector<std::string> load_all();

    [[nodiscard]] const std::vector<loaded_plugin>& plugins() const noexcept { return loaded_; }
    [[nodiscard]] bool knows_kind(const std::string& kind) const;
    // The display name for a kind ("files" -> "Files" when nothing better).
    [[nodiscard]] std::string kind_name(const std::string& kind) const;

    // Runs the bundle's on_commit hook with the file bytes. Returns nullopt
    // when the kind has no plugin, the hook declines, or the budget trips.
    std::optional<commit_hook_result> on_commit(const std::string& kind,
                                                const std::string& node_name,
                                                std::span<const std::byte> bytes);

  private:
    struct engine_box; // pimpl: keeps scrii headers out of this header

    std::filesystem::path root_;
    std::vector<loaded_plugin> loaded_;
    std::map<std::string, std::unique_ptr<engine_box>> engines_;
};

} // namespace ether::plugin
