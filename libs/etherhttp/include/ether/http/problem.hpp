#pragma once

#include <stdexcept>
#include <string>

#include <ether/http/types.hpp>

namespace ether::http {

// Handler-thrown error; the server renders it as an RFC 9457
// application/problem+json body.
class http_error : public std::runtime_error {
  public:
    http_error(http::status status_code, std::string title, std::string detail = std::string(),
               std::string type = "about:blank");

    [[nodiscard]] http::status status_code() const noexcept { return status_; }
    [[nodiscard]] const std::string& problem_title() const noexcept { return title_; }
    [[nodiscard]] const std::string& detail() const noexcept { return detail_; }
    [[nodiscard]] const std::string& type() const noexcept { return type_; }

  private:
    http::status status_;
    std::string title_;
    std::string detail_;
    std::string type_;
};

response make_problem(const http_error& err);
response make_problem(http::status status, std::string title, std::string detail = std::string());

} // namespace ether::http
