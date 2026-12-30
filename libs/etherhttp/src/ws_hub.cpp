#include "ether/http/ws_hub.hpp"

#include <algorithm>

namespace ether::http {

ws_hub::handle ws_hub::subscribe(const net::any_io_executor& executor,
                                 std::vector<std::string> channels, bool calls) {
    // A buffered channel: with the zero-size default, try_send only succeeds
    // while the receiving session happens to be parked, so a second event
    // arriving mid-write would evict a perfectly healthy subscriber.
    constexpr std::size_t kChannelBuffer = 256;
    auto chan = std::make_shared<channel>(executor, kChannelBuffer);
    {
        const std::lock_guard lock{mu_};
        subs_.push_back(subscription{std::move(channels), calls, chan});
    }
    return chan;
}

void ws_hub::unsubscribe(const handle& chan) {
    const std::lock_guard lock{mu_};
    std::erase_if(subs_, [&chan](const subscription& sub) { return sub.chan == chan; });
}

bool ws_hub::any_capable(const std::vector<std::string>& channels) {
    const std::lock_guard lock{mu_};
    for (const auto& sub : subs_) {
        if (!sub.calls) {
            continue;
        }
        for (const auto& watched : sub.spaces) {
            if (std::find(channels.begin(), channels.end(), watched) != channels.end()) {
                return true;
            }
        }
    }
    return false;
}

void ws_hub::publish(const std::string& space_id, std::string_view message) {
    const std::lock_guard lock{mu_};
    for (auto it = subs_.begin(); it != subs_.end();) {
        const bool watches =
            std::find(it->spaces.begin(), it->spaces.end(), space_id) != it->spaces.end();
        if (watches && !it->chan->try_send(boost::system::error_code{}, std::string{message})) {
            if (!it->chan->is_open()) {
                // Session closed its channel — drop the dead subscriber.
                it = subs_.erase(it);
                continue;
            }
            // Buffer full: a slow consumer misses this ping but stays
            // subscribed (journal pings are advisory; the next one wins).
        }
        ++it;
    }
}

} // namespace ether::http
