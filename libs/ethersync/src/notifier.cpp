#include "ether/sync/notifier.hpp"

#include <chrono>
#include <cstring>
#include <libpq-fe.h>
#include <spdlog/spdlog.h>
#include <sys/select.h>
#include <thread>

namespace ether::sync {

namespace {

// "<space-uuid>:<seq>" pings a space channel; "user:<uuid>:<kind>" pings a
// client's personal channel ("chat" or "notif"); "player:<uuid>:<json>" and
// "playlists:<uuid>:<json>" are data-carrying audio updates published to the
// space channel verbatim; "call:<uuid>:<json>" is a data-carrying call
// signaling envelope published to one user's personal channel verbatim.
// Either way the payload becomes a JSON text frame on the matching hub
// channel.
void dispatch(http::ws_hub& hub, const char* payload) {
    if (payload == nullptr) {
        return;
    }
    const std::string_view text{payload};
    if (text.starts_with("user:")) {
        const auto rest = text.substr(5);
        const auto colon = rest.find(':');
        if (colon == std::string_view::npos) {
            return;
        }
        const std::string_view user{rest.substr(0, colon)};
        const std::string_view kind{rest.substr(colon + 1)};
        if (kind != "chat" && kind != "notif") {
            return;
        }
        hub.publish("user:" + std::string{user}, "{\"" + std::string{kind} + "\":true}");
        return;
    }
    if (text.starts_with("call:")) {
        // Call signaling rides the user's CALL channel — subscribed only by
        // call-capable sockets (tray, phone). The body is sealed ciphertext;
        // this is a blind relay, and web sessions are never woken by rings.
        const auto rest = text.substr(5);
        const auto colon = rest.find(':');
        if (colon == std::string_view::npos) {
            return;
        }
        hub.publish("user:" + std::string{rest.substr(0, colon)} + ":calls",
                    std::string{rest.substr(colon + 1)});
        return;
    }
    if (text.starts_with("player:")) {
        // The player prefix must be matched before the generic space:seq
        // parse, whose colon split would treat "player" as a space id.
        const auto rest = text.substr(7);
        const auto colon = rest.find(':');
        if (colon == std::string_view::npos) {
            return;
        }
        hub.publish(std::string{rest.substr(0, colon)}, std::string{rest.substr(colon + 1)});
        return;
    }
    if (text.starts_with("playlists:")) {
        // Same deal: playlist edits ping their space's channel verbatim.
        const auto rest = text.substr(10);
        const auto colon = rest.find(':');
        if (colon == std::string_view::npos) {
            return;
        }
        hub.publish(std::string{rest.substr(0, colon)}, std::string{rest.substr(colon + 1)});
        return;
    }
    const auto colon = text.find(':');
    if (colon == std::string_view::npos) {
        return;
    }
    const std::string space_id{text.substr(0, colon)};
    const std::string seq{text.substr(colon + 1)};
    hub.publish(space_id, R"({"space":")" + space_id + R"(","seq":)" + seq + "}");
}

bool listen_and_pump(std::atomic<bool>& stop, const std::string& dsn, http::ws_hub& hub) {
    PGconn* conn = PQconnectdb(dsn.c_str());
    if (conn == nullptr || PQstatus(conn) != CONNECTION_OK) {
        spdlog::warn("notifier: connect failed: {}",
                     conn != nullptr ? PQerrorMessage(conn) : "out of memory");
        if (conn != nullptr) {
            PQfinish(conn);
        }
        return false;
    }
    PGresult* res = PQexec(conn, "LISTEN ether_journal");
    if (res == nullptr || PQresultStatus(res) != PGRES_COMMAND_OK) {
        spdlog::warn("notifier: LISTEN failed: {}",
                     res != nullptr ? PQerrorMessage(conn) : "out of memory");
        if (res != nullptr) {
            PQclear(res);
        }
        PQfinish(conn);
        return false;
    }
    PQclear(res);
    spdlog::info("notifier: listening on ether_journal");

    while (!stop.load()) {
        const int fd = PQsocket(conn);
        fd_set read_fds;
        FD_ZERO(&read_fds);
        FD_SET(fd, &read_fds);
        timeval timeout{.tv_sec = 1, .tv_usec = 0};
        const int ready = select(fd + 1, &read_fds, nullptr, nullptr, &timeout);
        if (stop.load()) {
            break;
        }
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (ready > 0 && PQconsumeInput(conn) == 0) {
            spdlog::warn("notifier: connection lost: {}", PQerrorMessage(conn));
            break;
        }
        if (PQstatus(conn) != CONNECTION_OK) {
            break;
        }
        PGnotify* notification = nullptr;
        while ((notification = PQnotifies(conn)) != nullptr) {
            dispatch(hub, notification->extra);
            PQfreemem(notification);
        }
    }
    PQfinish(conn);
    return true;
}

} // namespace

notifier::notifier(std::string dsn, http::ws_hub& hub) : dsn_(std::move(dsn)), hub_(hub) {}

notifier::~notifier() {
    stop();
}

void notifier::start() {
    thread_ = std::thread{[this] { run(); }};
}

void notifier::stop() {
    if (stop_.exchange(true)) {
        return;
    }
    if (thread_.joinable()) {
        thread_.join();
    }
}

void notifier::run() {
    while (!stop_.load()) {
        (void)listen_and_pump(stop_, dsn_, hub_);
        if (!stop_.load()) {
            std::this_thread::sleep_for(std::chrono::seconds{2});
        }
    }
}

} // namespace ether::sync
