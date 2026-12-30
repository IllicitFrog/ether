#pragma once

#include <boost/asio/any_io_executor.hpp>
#include <boost/asio/experimental/concurrent_channel.hpp>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace ether::http {

namespace net = boost::asio;

// Fan-out for WebSocket push: subscribers watch a set of channels; publish
// delivers a text message to every subscriber watching that channel. A
// subscriber may flag itself call-capable, which additionally exposes
// any_capable for delivery reports on call-related channels.
class ws_hub {
  public:
    // concurrent_channel, not channel: publish() runs on the notifier's
    // own thread while the io thread drives receive/cancel — the plain
    // channel is documented thread-unsafe.
    using channel =
        net::experimental::concurrent_channel<void(boost::system::error_code, std::string)>;
    using handle = std::shared_ptr<channel>;

    handle subscribe(const net::any_io_executor& executor, std::vector<std::string> channels,
                     bool calls = false);
    void unsubscribe(const handle& chan);
    void publish(const std::string& space_id, std::string_view message);
    // Whether any live call-capable subscriber watches one of the channels —
    // the delivery check for rings (web sockets are never call-capable).
    bool any_capable(const std::vector<std::string>& channels);

  private:
    struct subscription {
        std::vector<std::string> spaces;
        bool calls{false};
        handle chan;
    };

    std::mutex mu_;
    std::vector<subscription> subs_;
};

} // namespace ether::http
