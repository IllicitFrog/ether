find_package(Catch2 CONFIG REQUIRED)
list(APPEND CMAKE_MODULE_PATH ${Catch2_DIR})

add_executable(ether_tests
  auth_e2e_test.cpp
  config_test.cpp
  db_test.cpp
  password_test.cpp
  plugin_host_test.cpp
  problem_test.cpp
  router_test.cpp)
target_link_libraries(ether_tests
  PRIVATE ether::core ether::http ether::db ether::auth ether::api Catch2::Catch2WithMain)
ether_enable_warnings(ether_tests)

include(Catch)
catch_discover_tests(ether_tests)
