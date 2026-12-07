#pragma once

#include <boost/json.hpp>
#include <string>

#include <ether/http/problem.hpp>

namespace ether::http {

namespace json = boost::json;

// Request-body helpers that throw http_error(400, ...) on malformed input,
// so handlers stay free of JSON plumbing.
inline json::object require_object(const request& req) {
    boost::system::error_code ec;
    const auto parsed = json::parse(req.body(), ec);
    if (ec || !parsed.is_object()) {
        throw http_error(http::status::bad_request, "Malformed JSON body",
                         "request body must be a JSON object");
    }
    return parsed.as_object();
}

inline std::string require_string(const json::object& obj, const char* key) {
    const auto* value = obj.if_contains(key);
    if (value == nullptr || !value->is_string()) {
        throw http_error(http::status::bad_request, "Invalid request field",
                         std::string{"expected a string field: "} + key);
    }
    return std::string{value->get_string()};
}

inline response make_json(http::status status_code, const json::value& body) {
    response res{status_code, 11};
    res.set(http::field::content_type, "application/json");
    res.body() = json::serialize(body);
    res.prepare_payload();
    return res;
}

} // namespace ether::http
