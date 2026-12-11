#pragma once

// Federation verification hooks, implemented by ether::fed::instance and
// injected into the http server. Kept as an abstract interface here so the
// http library does not depend on the federation module (the dependency
// runs the other way — same pattern as body_source).

#include <optional>
#include <string>

#include <ether/http/types.hpp>

namespace ether::http {

class federation_hooks {
  public:
    virtual ~federation_hooks() = default;

    // Verifies the signed-request headers on a /federation/v1 request.
    // Returns the pinned sender's domain, or nullopt on any failure
    // (bad headers, stale timestamp, unknown key, bad signature, replay).
    virtual std::optional<std::string> verify_request(const request& req) = 0;

    // Signs the response body and status with the instance key, bound to
    // the request nonce, so the friend can authenticate what it received.
    virtual void sign_response(response_base& res, std::string_view request_nonce) = 0;
};

} // namespace ether::http
