#include "ether/http/ws_hub.hpp"

#include <algorithm>

namespace ether::http {

ws_hub::handle ws_hub::subscribe(const net::any_io_executor& executor,
                                 std::vector<std::string> space_ids) {
    auto chan = std::make_shared<channel>(executor);
    {
        const std::lock_guard lock{mu_};
        subs_.push_back(subscription{std::move(space_ids), chan});
    }
    return chan;
}

void ws_hub::unsubscribe(const handle& chan) {
    const std::lock_guard lock{mu_};
    std::erase_if(subs_, [&chan](const subscription& sub) { return sub.chan == chan; });
}

void ws_hub::publish(const std::string& space_id, std::string_view message) {
    const std::lock_guard lock{mu_};
    for (auto it = subs_.begin(); it != subs_.end();) {
        const bool watches =
            std::find(it->spaces.begin(), it->spaces.end(), space_id) != it->spaces.end();
        if (watches && !it->chan->try_send(boost::system::error_code{}, std::string{message})) {
            it = subs_.erase(it); // full or closed: drop the dead subscriber
            continue;
        }
        ++it;
    }
}

} // namespace ether::http
