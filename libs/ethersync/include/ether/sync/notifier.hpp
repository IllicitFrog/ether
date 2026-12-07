#pragma once

#include <atomic>
#include <string>
#include <thread>

#include <ether/http/ws_hub.hpp>

namespace ether::sync {

// Bridges PostgreSQL NOTIFY on the journal channel to the WebSocket hub.
// Runs a dedicated listener connection on its own thread with reconnect.
class notifier {
  public:
    notifier(std::string dsn, http::ws_hub& hub);
    ~notifier();

    notifier(const notifier&) = delete;
    notifier& operator=(const notifier&) = delete;

    void start();
    void stop();

  private:
    void run();

    std::string dsn_;
    http::ws_hub& hub_;
    std::thread thread_;
    std::atomic<bool> stop_{false};
};

} // namespace ether::sync
