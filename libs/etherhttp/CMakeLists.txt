add_library(ether_http STATIC
  src/router.cpp
  src/problem.cpp
  src/metrics.cpp
  src/rate_limit.cpp
  src/proxy.cpp
  src/server.cpp
  src/static.cpp
  src/ws_hub.cpp)
add_library(ether::http ALIAS ether_http)

target_include_directories(ether_http PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(ether_http PUBLIC cxx_std_23)

target_link_libraries(ether_http
  PUBLIC Boost::headers Boost::system Boost::url Boost::json OpenSSL::SSL OpenSSL::Crypto
  PRIVATE spdlog::spdlog)

ether_enable_warnings(ether_http)
