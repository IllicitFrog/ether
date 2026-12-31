#include "ether/http/router.hpp"

#include <boost/url.hpp>

#include <format>

#include <ether/http/problem.hpp>

namespace ether::http {

namespace {

// Segment comparison shared by match(), the 405 scan and path_matches: callers
// hand in both segment lists so the request path is split once, not per route.
bool segments_match(const std::vector<std::string>& want, const std::vector<std::string>& have,
                    router::params* out) {
    if (want.size() != have.size()) {
        return false;
    }
    router::params collected;
    for (std::size_t i = 0; i < want.size(); ++i) {
        const std::string_view pattern_seg{want[i]};
        if (pattern_seg.size() >= 2 && pattern_seg.front() == '{' && pattern_seg.back() == '}') {
            collected.emplace(std::string{pattern_seg.substr(1, pattern_seg.size() - 2)}, have[i]);
            continue;
        }
        if (pattern_seg != have[i]) {
            return false;
        }
    }
    if (out != nullptr) {
        *out = std::move(collected);
    }
    return true;
}

} // namespace

std::vector<std::string> router::split_segments(std::string_view path) {
    std::vector<std::string> segments;
    std::size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') {
            ++i;
        }
        std::size_t j = i;
        while (j < path.size() && path[j] != '/') {
            ++j;
        }
        if (j > i) {
            segments.emplace_back(path.substr(i, j - i));
        }
        i = j;
    }
    return segments;
}

bool router::path_matches(const route& candidate, std::string_view path, params* out) {
    return segments_match(candidate.segments, split_segments(path), out);
}

std::string router::normalized_path(const request& req) {
    const auto parsed = boost::urls::parse_origin_form(req.target());
    if (!parsed.has_value()) {
        return {};
    }
    std::string out;
    for (const auto& segment : split_segments(std::string{parsed->path()})) {
        out += '/';
        out += segment;
    }
    return out;
}

const router::route* router::match(http::verb method, std::string_view path, params* out) const {
    // Split once for the whole scan: match() used to re-split the same
    // request path for every registered route.
    const auto have = split_segments(path);
    for (const auto& entry : routes_) {
        if (entry.method == method && segments_match(entry.segments, have, out)) {
            return &entry;
        }
    }
    return nullptr;
}

void router::add(http::verb method, std::string pattern, handler handle) {
    routes_.push_back(route{method, pattern, split_segments(pattern), std::move(handle)});
}

void router::use(guard gate) {
    guards_.push_back(std::move(gate));
}

net::awaitable<response> router::dispatch(const request& req, std::string* matched_route) const {
    const auto parsed = boost::urls::parse_origin_form(req.target());
    if (!parsed.has_value()) {
        co_return make_problem(http::status::bad_request, "Invalid request target");
    }
    const std::string path{parsed->path()};

    for (const auto& gate : guards_) {
        if (auto blocked = co_await gate(req)) {
            co_return std::move(*blocked);
        }
    }

    params route_params;
    if (const route* found = match(req.method(), path, &route_params)) {
        if (matched_route != nullptr) {
            *matched_route = found->pattern;
        }
        co_return co_await found->handle(req, route_params);
    }

    const auto have = split_segments(path);
    for (const auto& entry : routes_) {
        if (segments_match(entry.segments, have, nullptr)) {
            co_return make_problem(
                http::status::method_not_allowed, "Method Not Allowed",
                std::format("method {} not supported on {}", req.method_string(), path));
        }
    }
    co_return make_problem(http::status::not_found, "Not Found", "no route matches " + path);
}

} // namespace ether::http
