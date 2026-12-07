#include "ether/core/plugin_host.hpp"

#include <format>
#include <utility>

namespace ether::plugin {

host::host() : host(engine_limits{}) {}

host::host(const engine_limits& limits)
    : limits_(limits),
      engine_(std::make_unique<scrii::scrii>(
          1, scrii::SandboxLimits{limits_.max_bytes, limits_.max_steps, limits_.max_millis})) {}

host::~host() = default;

bool host::self_test() {
    if (!engine_) {
        last_error_ = "engine unavailable";
        return false;
    }

    const auto run = engine_->exec("var __ether_m0_selftest = 40 + 2");
    if (!run.ok()) {
        last_error_ = std::format("self-test script failed: {}: {}", run.status_name(), run.msg());
        return false;
    }

    try {
        scrii::Var value = engine_->at("__ether_m0_selftest");
        if (value.type_of() != scrii::var_type::INT || value.get<int>() != 42) {
            last_error_ = "self-test produced an unexpected result";
            return false;
        }
    } catch (const scrii::ScriptError& err) {
        last_error_ = std::format("self-test readback failed: {}", err.what());
        return false;
    }

    last_error_.clear();
    return true;
}

} // namespace ether::plugin
