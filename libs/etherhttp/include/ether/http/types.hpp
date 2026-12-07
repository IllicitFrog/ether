#pragma once

#include <boost/asio.hpp>
#include <boost/beast/http.hpp>

namespace ether::http {

namespace net = boost::asio;
namespace http = boost::beast::http;

using field = http::field;
using status = http::status;
using verb = http::verb;

using request = http::request<http::string_body>;
using response = http::response<http::string_body>;

} // namespace ether::http
