#pragma once

#include <filesystem>
#include <string>

#include <ether/http/router.hpp>

namespace ether::http {

// Serves a filesystem tree under the router with SPA fallback: unknown
// non-API paths render index.html. Responses carry a strict security header
// set (CSP, nosniff, frame-deny, referrer policy). `frame_origin`, when set
// (e.g. the configured office editor), is additionally allowed as a frame
// src and form action so the SPA can embed it. Call only when the root
// exists; routing an empty root is an error.
void serve_directory(router& routes, const std::filesystem::path& root,
                     const std::string& frame_origin = "");

} // namespace ether::http
