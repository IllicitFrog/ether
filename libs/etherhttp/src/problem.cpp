#include "ether/http/problem.hpp"

#include <boost/json.hpp>

namespace ether::http {

http_error::http_error(http::status status_code, std::string title, std::string detail,
                       std::string type)
    : std::runtime_error(title), status_(status_code), title_(std::move(title)),
      detail_(std::move(detail)), type_(std::move(type)) {}

response make_problem(const http_error& err) {
    boost::json::object body;
    body["type"] = err.type();
    body["title"] = err.problem_title();
    body["status"] = static_cast<std::int64_t>(err.status_code());
    if (!err.detail().empty()) {
        body["detail"] = err.detail();
    }

    response res{err.status_code(), 11};
    res.set(http::field::content_type, "application/problem+json");
    res.body() = boost::json::serialize(body);
    res.prepare_payload();
    return res;
}

response make_problem(http::status status_code, std::string title, std::string detail) {
    return make_problem(http_error{status_code, std::move(title), std::move(detail)});
}

} // namespace ether::http
