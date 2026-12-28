#pragma once

// Federation verification hooks (ether::fed::instance implements them): an abstract interface
// so the http library never depends on the federation module — the dependency runs the other way.

#include <optional>
#include <string>

#include <ether/http/types.hpp>

namespace ether::http {

class federation_hooks {
  public:
    virtual ~federation_hooks() = default;

    // Verifies signed-request headers on a /federation/v1 request; returns the pinned sender's
    // domain, or nullopt on any failure (bad headers, stale ts, unknown key, bad sig, replay).
    virtual std::optional<std::string> verify_request(const request& req) = 0;

    // Signs the response body and status with the instance key, bound to
    // the request nonce, so the friend can authenticate what it received.
    virtual void sign_response(response_base& res, std::string_view request_nonce) = 0;
};

} // namespace ether::http
