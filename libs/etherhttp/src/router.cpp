#include "ether/http/router.hpp"

#include <boost/url.hpp>

#include <format>

#include <ether/http/problem.hpp>

namespace ether::http {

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
    const auto want = candidate.segments;
    const auto have = split_segments(path);
    if (want.size() != have.size()) {
        return false;
    }
    params collected;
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
    for (const auto& entry : routes_) {
        if (entry.method == method && path_matches(entry, path, out)) {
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

    for (const auto& entry : routes_) {
        if (path_matches(entry, path, nullptr)) {
            co_return make_problem(
                http::status::method_not_allowed, "Method Not Allowed",
                std::format("method {} not supported on {}", req.method_string(), path));
        }
    }
    co_return make_problem(http::status::not_found, "Not Found", "no route matches " + path);
}

} // namespace ether::http
