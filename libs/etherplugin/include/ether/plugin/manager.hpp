#pragma once

#include <boost/json/object.hpp>
#include <boost/json/value.hpp>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <shared_mutex>
#include <span>
#include <string>
#include <vector>

namespace ether::plugin {

struct loaded_plugin {
    std::string kind; // space kind this plugin provides ("files" is builtin)
    std::string name; // display name
    std::string icon; // UI icon hint ("photo", "board", "book", "file", ...)
    int version{1};
    bool enabled{true};
    std::string path; // bundle script path
};

// Context passed to plugin hooks (render, on_action, on_commit).
struct call_context {
    std::string space_id;
    std::string space_name;
    std::string user_id;
    std::string user_email;
    std::string role;
    boost::json::object state;
};

// Scoped database callbacks provided by the host during a plugin call.
struct host_callbacks {
    // Upserts/inserts a plugin record; returns its uuid.
    std::function<std::string(const std::string& record_type, const boost::json::value& data,
                              const std::optional<std::string>& id,
                              const std::optional<std::string>& node_id,
                              const std::string& sort_key)>
        db_put;
    // Queries plugin records for the current space.
    std::function<boost::json::array(const std::string& record_type,
                                     const std::optional<std::string>& node_id, int limit,
                                     int offset)>
        db_query;
    // Deletes a plugin record by id in the current space.
    std::function<bool(const std::string& id)> db_delete;
};

struct commit_event {
    std::string node_id;
    std::string version_id;
    std::string name;
    std::int64_t size{0};
    std::span<const std::byte> bytes;
};

struct action_result {
    boost::json::object state;
    std::string toast;
};

// Loads plugin bundles (one guarded scrii engine per bundle) from a root
// directory shaped as <root>/<kind>/plugin.scr. Each bundle assigns a
// top-level `plugin` object {kind, name, version, icon?} and may define:
//   fn on_commit(ctx, event)
//   fn render(ctx) -> ui_node
//   fn on_action(ctx, action, payload) -> {state?, toast?}
class manager {
  public:
    explicit manager(const std::filesystem::path& root);
    ~manager();

    manager(const manager&) = delete;
    manager& operator=(const manager&) = delete;

    // Scans the root (also used for hot-reload); returns bundles that failed.
    std::vector<std::string> load_all();

    [[nodiscard]] std::vector<loaded_plugin> plugins() const;
    [[nodiscard]] bool knows_kind(const std::string& kind) const;
    [[nodiscard]] bool has_plugin(const std::string& kind) const;
    [[nodiscard]] bool is_enabled(const std::string& kind) const;
    void set_enabled(const std::string& kind, bool enabled);
    [[nodiscard]] std::string kind_name(const std::string& kind) const;

    void on_commit(const std::string& kind, const call_context& ctx, const commit_event& event,
                   const host_callbacks& host);

    boost::json::value render(const std::string& kind, const call_context& ctx,
                              const host_callbacks& host);

    action_result on_action(const std::string& kind, const call_context& ctx,
                            const std::string& action, const boost::json::object& payload,
                            const host_callbacks& host);

  private:
    struct engine_box; // pimpl: keeps scrii headers out of this header

    mutable std::shared_mutex mu_;
    std::filesystem::path root_;
    std::vector<loaded_plugin> loaded_;
    std::map<std::string, std::shared_ptr<engine_box>> engines_;
    std::set<std::string> disabled_;
};

} // namespace ether::plugin
