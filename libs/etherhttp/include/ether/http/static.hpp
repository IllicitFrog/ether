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

// Serves a third-party static app (the draw.io editor) at a literal prefix
// with arbitrary depth and no SPA fallback. Responses are frameable (the SPA
// embeds it in an iframe) but otherwise carry the same strict header set.
// Register BEFORE serve_directory: routes match by registration order and
// its /{a} patterns would otherwise swallow the subtree.
void serve_subtree(router& routes, const std::string& prefix, const std::filesystem::path& root);

// Serves a single file at a literal url (get + head, no SPA fallback).
// Register BEFORE serve_directory: its /{a} catch-alls would swallow it.
void serve_file(router& routes, const std::string& url, const std::filesystem::path& path);

} // namespace ether::http
