#include <ether/http/rate_limit.hpp>

namespace ether::http {

bool rate_limiter::allow(const std::string& key, std::size_t limit, std::chrono::seconds window) {
    if (window.count() <= 0) {
        return true; // disabled
    }
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const std::uint64_t wid =
        static_cast<std::uint64_t>(now / window); // integer division = window id
    std::lock_guard lock{mu_};
    // Prune stale buckets BEFORE taking any reference into the map — erasing
    // stale entries after would free the very node `slot` points into.
    if (buckets_.size() > 10'000) {
        for (auto it = buckets_.begin(); it != buckets_.end();) {
            it = it->second.window_id != wid ? buckets_.erase(it) : std::next(it);
        }
    }
    auto& slot = buckets_[key];
    if (slot.window_id != wid) {
        slot.window_id = wid;
        slot.count = 0;
    }
    if (slot.count >= limit) {
        return false;
    }
    ++slot.count;
    return true;
}

} // namespace ether::http
