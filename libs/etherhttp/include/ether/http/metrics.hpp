#pragma once

#include <chrono>
#include <map>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ether::http {

// Minimal Prometheus-exposition registry: labeled counters and gauges, plus
// process uptime. Rendered in Prometheus text format for /metrics.
class registry {
  public:
    using labels = std::vector<std::pair<std::string, std::string>>;

    void inc(std::string_view name, const labels& label_set = {}, double value = 1);
    void set_gauge(std::string_view name, double value, const labels& label_set = {});
    [[nodiscard]] std::string render() const;

  private:
    using series = std::map<std::string, double>; // rendered label set -> value

    mutable std::mutex mu_;
    std::map<std::string, series> counters_;
    std::map<std::string, series> gauges_;
    std::chrono::steady_clock::time_point started_{std::chrono::steady_clock::now()};
};

} // namespace ether::http
