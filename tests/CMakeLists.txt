find_package(Catch2 CONFIG REQUIRED)
list(APPEND CMAKE_MODULE_PATH ${Catch2_DIR})

add_executable(ether_tests
  admin_e2e_test.cpp
  auth_e2e_test.cpp
  chunker_test.cpp
  compress_test.cpp
  config_test.cpp
  crypt_test.cpp
  db_test.cpp
  hash_test.cpp
  image_test.cpp
  plugin_pictures_test.cpp
  object_store_test.cpp
  password_test.cpp
  plugin_host_test.cpp
  problem_test.cpp
  repo_test.cpp
  router_test.cpp
  store_test.cpp
  sync_agent_test.cpp
  sync_e2e_test.cpp
  web_e2e_test.cpp)
target_link_libraries(ether_tests
  PRIVATE ether::core ether::http ether::db ether::auth ether::api ether::store ether::sync
          ether::client ether::image ether::plugin Catch2::Catch2WithMain)
target_include_directories(ether_tests PRIVATE ${PROJECT_SOURCE_DIR}/external/stb)
target_compile_definitions(ether_tests PRIVATE ETHER_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
ether_enable_warnings(ether_tests)

include(Catch)
catch_discover_tests(ether_tests)
