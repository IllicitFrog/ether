#include "ether/http/metrics.hpp"

#include <chrono>
#include <format>

namespace ether::http {
namespace {

std::string label_key(const registry::labels& label_set) {
    if (label_set.empty()) {
        return {};
    }
    std::string key;
    for (const auto& [name, value] : label_set) {
        if (!key.empty()) {
            key.push_back(',');
        }
        key += name;
        key += "=\"";
        for (const char c : value) {
            if (c == '\\' || c == '"') {
                key.push_back('\\');
            }
            key.push_back(c);
        }
        key += "\"";
    }
    return key;
}

} // namespace

void registry::inc(std::string_view name, const labels& label_set, double value) {
    const std::lock_guard lock{mu_};
    counters_[std::string{name}][label_key(label_set)] += value;
}

void registry::set_gauge(std::string_view name, double value, const labels& label_set) {
    const std::lock_guard lock{mu_};
    gauges_[std::string{name}][label_key(label_set)] = value;
}

std::string registry::render() const {
    const std::lock_guard lock{mu_};

    std::string out;
    for (const auto& [name, per_label] : counters_) {
        out += std::format("# TYPE {} counter\n", name);
        for (const auto& [key, value] : per_label) {
            out += key.empty() ? name : std::format("{}{{{}}}", name, key);
            out += std::format(" {:g}\n", value);
        }
    }
    for (const auto& [name, per_label] : gauges_) {
        out += std::format("# TYPE {} gauge\n", name);
        for (const auto& [key, value] : per_label) {
            out += key.empty() ? name : std::format("{}{{{}}}", name, key);
            out += std::format(" {:g}\n", value);
        }
    }

    const auto uptime = std::chrono::steady_clock::now() - started_;
    out += "# TYPE ether_uptime_seconds gauge\n";
    out +=
        std::format("ether_uptime_seconds {:g}\n", std::chrono::duration<double>(uptime).count());
    return out;
}

} // namespace ether::http
