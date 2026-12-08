#pragma once

#include <chrono>
#include <cstddef>
#include <map>
#include <mutex>
#include <string>

namespace ether::http {

// Fixed-window rate limiter keyed by arbitrary strings (e.g. "login:user@x").
// Windows align to multiples of the window length since the epoch, so a burst
// at a boundary can cost up to one extra window of credit — acceptable for
// brute-force throttling. Thread-safe; entries are pruned lazily.
class rate_limiter {
  public:
    // Returns true when the key is under `limit` events in the current window
    // (and counts the event); false when the key is over budget.
    bool allow(const std::string& key, std::size_t limit, std::chrono::seconds window);

    // Drops all counters (used by tests and admin tooling).
    void reset();

    std::size_t tracked_keys();

  private:
    struct bucket {
        std::uint64_t window_id{0};
        std::size_t count{0};
    };
    std::mutex mu_;
    std::map<std::string, bucket> buckets_;
};

} // namespace ether::http
