#include "ether/plugin/manager.hpp"

#include <memory>
#include <spdlog/spdlog.h>

#include <ether/image/image.hpp>

// Never forward-declare scrii::scrii — the class name shadows the scrii
// namespace and breaks scrii's own headers. Always include <scrii.hpp>.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wshadow"
#include <scrii.hpp>
#pragma GCC diagnostic pop

namespace ether::plugin {

namespace {

namespace var = scrii::var;

scrii::Var str(std::string value) {
    return scrii::Var(std::move(value), scrii::var_type::STRING);
}

scrii::Var nil() {
    return scrii::Var(nullptr, scrii::var_type::NONE);
}

scrii::Var number(double value) {
    return scrii::Var(value, scrii::var_type::DOUBLE);
}

// Native service: image_meta(bytes) -> object or nil
scrii::Var service_image_meta(std::vector<scrii::Var> args) {
    if (args.size() != 1 || args[0].type_of() != scrii::var_type::STRING) {
        return nil();
    }
    const std::string bytes = args[0].get<std::string>();
    const auto meta = ether::image::extract_meta(
        {reinterpret_cast<const std::byte*>(bytes.data()), bytes.size()});
    if (!meta.has_value()) {
        return nil();
    }
    var::table out;
    out["taken_at"] = str(meta->taken_at);
    out["lat"] = meta->lat.has_value() ? number(*meta->lat) : nil();
    out["lon"] = meta->lon.has_value() ? number(*meta->lon) : nil();
    out["make"] = str(meta->make);
    out["model"] = str(meta->model);
    out["width"] = scrii::Var(meta->width, scrii::var_type::INT);
    out["height"] = scrii::Var(meta->height, scrii::var_type::INT);
    return scrii::Var(std::move(out));
}

std::string string_field(const var::table& obj, const char* key) {
    const auto it = obj.find(key);
    if (it == obj.end() || it->second.type_of() != scrii::var_type::STRING) {
        return {};
    }
    scrii::Var value = it->second;
    return value.get<std::string>();
}

double number_field(const var::table& obj, const char* key, bool& present) {
    const auto it = obj.find(key);
    present = it != obj.end() && it->second.type_of() != scrii::var_type::NONE;
    if (!present) {
        return 0.0;
    }
    scrii::Var value = it->second;
    switch (value.type_of()) {
    case scrii::var_type::INT:
        return static_cast<double>(value.get<int>());
    case scrii::var_type::FLOAT:
        return static_cast<double>(value.get<float>());
    case scrii::var_type::DOUBLE:
        return value.get<double>();
    default:
        present = false;
        return 0.0;
    }
}

} // namespace

struct manager::engine_box {
    std::unique_ptr<scrii::scrii> engine;
};

manager::manager(const std::filesystem::path& root) : root_{root} {}

manager::~manager() = default;

bool manager::knows_kind(const std::string& kind) const {
    if (kind == "files") {
        return true;
    }
    return engines_.count(kind) != 0;
}

std::string manager::kind_name(const std::string& kind) const {
    if (kind == "files") {
        return "Files";
    }
    for (const auto& plugin : loaded_) {
        if (plugin.kind == kind) {
            return plugin.name;
        }
    }
    return kind;
}

std::vector<std::string> manager::load_all() {
    std::vector<std::string> failures;
    loaded_.clear();
    engines_.clear();

    std::error_code ec;
    if (!std::filesystem::is_directory(root_, ec)) {
        return failures;
    }
    for (const auto& entry : std::filesystem::directory_iterator{root_, ec}) {
        if (!entry.is_directory()) {
            continue;
        }
        const std::filesystem::path script = entry.path() / "plugin.scr";
        if (!std::filesystem::is_regular_file(script, ec)) {
            continue;
        }
        auto box = std::make_unique<engine_box>();
        // Generous heap: file bytes flow through the event object.
        box->engine = std::make_unique<scrii::scrii>(
            1, scrii::SandboxLimits{256ull * 1024 * 1024, 5'000'000, 10'000});
        box->engine->insert("image_meta", scrii::Var{var::function{&service_image_meta}},
                            "image_meta(bytes): decode exif/dimensions");

        const auto run = box->engine->exec_file(script);
        if (!run.ok()) {
            failures.push_back(script.string() + ": " + run.status_name() + ": " + run.msg());
            continue;
        }
        loaded_plugin meta;
        meta.path = script.string();
        try {
            scrii::Var manifest = box->engine->at("plugin");
            if (manifest.type_of() != scrii::var_type::OBJECT) {
                throw std::runtime_error{"missing top-level `plugin` object"};
            }
            var::table fields = manifest.get<var::table>();
            meta.kind = string_field(fields, "kind");
            meta.name = string_field(fields, "name");
        } catch (const std::exception& err) {
            failures.push_back(script.string() + ": " + err.what());
            continue;
        }
        if (meta.kind.empty() || meta.kind == "files") {
            failures.push_back(script.string() + ": kind must be set and not 'files'");
            continue;
        }
        if (!box->engine->contains("on_commit")) {
            failures.push_back(script.string() + ": no on_commit hook");
            continue;
        }
        spdlog::info("plugin loaded: kind={} name={} ({})", meta.kind, meta.name, meta.path);
        loaded_.push_back(meta);
        engines_[meta.kind] = std::move(box);
    }
    return failures;
}

std::optional<commit_hook_result> manager::on_commit(const std::string& kind,
                                                     const std::string& node_name,
                                                     std::span<const std::byte> bytes) {
    const auto it = engines_.find(kind);
    if (it == engines_.end()) {
        return std::nullopt;
    }
    try {
        scrii::Var hook = it->second->engine->at("on_commit");
        var::table event;
        event["name"] = str(node_name);
        event["bytes"] =
            str(std::string{reinterpret_cast<const char*>(bytes.data()), bytes.size()});
        scrii::Var result = hook.get<var::function>()({scrii::Var(std::move(event))});
        if (result.type_of() != scrii::var_type::OBJECT) {
            return std::nullopt;
        }
        var::table fields = result.get<var::table>();
        commit_hook_result out;
        out.taken_at = string_field(fields, "taken_at");
        out.make = string_field(fields, "make");
        out.model = string_field(fields, "model");
        bool present = false;
        const double lat = number_field(fields, "lat", present);
        out.lat = present ? std::optional{lat} : std::nullopt;
        const double lon = number_field(fields, "lon", present);
        out.lon = present ? std::optional{lon} : std::nullopt;
        auto width = fields.find("width");
        if (width != fields.end() && width->second.type_of() == scrii::var_type::INT) {
            scrii::Var value = width->second;
            out.width = value.get<int>();
        }
        auto height = fields.find("height");
        if (height != fields.end() && height->second.type_of() == scrii::var_type::INT) {
            scrii::Var value = height->second;
            out.height = value.get<int>();
        }
        return out;
    } catch (const std::exception& err) {
        spdlog::warn("plugin on_commit failed for kind {}: {}", kind, err.what());
        return std::nullopt;
    }
}

} // namespace ether::plugin
