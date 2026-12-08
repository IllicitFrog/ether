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
    auto& slot = buckets_[key];
    if (slot.window_id != wid) {
        // Prune stale buckets while we hold the lock (bounded by key count).
        if (buckets_.size() > 10'000) {
            for (auto it = buckets_.begin(); it != buckets_.end();) {
                it = it->second.window_id != wid ? buckets_.erase(it) : std::next(it);
            }
        }
        slot.window_id = wid;
        slot.count = 0;
    }
    if (slot.count >= limit) {
        return false;
    }
    ++slot.count;
    return true;
}

void rate_limiter::reset() {
    std::lock_guard lock{mu_};
    buckets_.clear();
}

std::size_t rate_limiter::tracked_keys() {
    std::lock_guard lock{mu_};
    return buckets_.size();
}

} // namespace ether::http
