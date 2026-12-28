find_package(Catch2 CONFIG REQUIRED)
list(APPEND CMAKE_MODULE_PATH ${Catch2_DIR})

add_executable(ether_tests
  admin_e2e_test.cpp
  audio_e2e_test.cpp
  auth_e2e_test.cpp
  backup_e2e_test.cpp
  board_e2e_test.cpp
  calendar_e2e_test.cpp
  chat_keys_e2e_test.cpp
  chunker_test.cpp
  client_crypto_test.cpp
  client_spaces_test.cpp
  ctl_config_test.cpp
  compress_test.cpp
  config_test.cpp
  contacts_e2e_test.cpp
  crypt_test.cpp
  db_test.cpp
  dr_restore_test.cpp
  feeds_test.cpp
  federation_test.cpp
  gallery_e2e_test.cpp
  hash_test.cpp
  http_keepalive_test.cpp
  image_test.cpp
  jwt_test.cpp
  messages_e2e_test.cpp
  object_store_test.cpp
  office_e2e_test.cpp
  password_test.cpp
  problem_test.cpp
  recipe_bundles_e2e_test.cpp
  recipes_e2e_test.cpp
  repo_test.cpp
  router_test.cpp
  scraper_test.cpp
  settings_e2e_test.cpp
  spaces_core_e2e_test.cpp
  store_test.cpp
  sync_agent_test.cpp
  sync_e2e_test.cpp
  vault_e2e_test.cpp
  web_e2e_test.cpp
  proxy_test.cpp
  zip_test.cpp)
target_link_libraries(ether_tests
  PRIVATE ether::core ether::http ether::db ether::auth ether::api ether::store ether::sync
          ether::client ether::image Catch2::Catch2WithMain ZLIB::ZLIB ${ETHER_WEBP_TARGET})
target_include_directories(ether_tests PRIVATE ${PROJECT_SOURCE_DIR}/external/stb)
target_compile_definitions(ether_tests PRIVATE ETHER_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
ether_enable_warnings(ether_tests)

# ---- fuzz harness ---------------------------------------------------------------
# Corpus replay driver (portable: runs in ctest) + optional libFuzzer target
# when the compiler supports it (clang). No fuzzing dependency is pinned; the
# flag set is only applied when the probe below succeeds.
add_executable(ether_fuzz fuzz/fuzz_parsers.cpp)
target_link_libraries(ether_fuzz PRIVATE ether::content ether::http ether::image)
ether_enable_warnings(ether_fuzz)

file(GLOB ETHER_FUZZ_CORPUS ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/*)
add_test(
  NAME "fuzz corpus replay"
  COMMAND ether_fuzz ${ETHER_FUZZ_CORPUS})

include(CheckCXXSourceCompiles)
# Declared in the top-level CMakeLists so it shows up in cmake-gui:
#   cmake --preset debug -DETHER_ENABLE_FUZZING=ON
# check_cxx_source_compiles cannot probe the flag (CMake injects main(),
# which collides with libFuzzer's), so clang is required explicitly.
if(ETHER_ENABLE_FUZZING)
  if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "ETHER_ENABLE_FUZZING requires clang (libFuzzer runtime)")
  endif()
  add_executable(ether_fuzz_libfuzzer fuzz/fuzz_parsers.cpp)
  target_compile_definitions(ether_fuzz_libfuzzer PRIVATE ETHER_FUZZ)
  target_compile_options(ether_fuzz_libfuzzer PRIVATE -fsanitize=fuzzer)
  target_link_options(ether_fuzz_libfuzzer PRIVATE -fsanitize=fuzzer)
  target_link_libraries(ether_fuzz_libfuzzer PRIVATE ether::content ether::http ether::image)
  # Short bounded run keeps CI honest without a fuzzing budget.
  add_test(
    NAME "fuzz libfuzzer 5s smoke"
    COMMAND ether_fuzz_libfuzzer -max_total_time=5 -rss_limit_mb=2048
            ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus)
endif()

include(Catch)
# Unit tests are milliseconds; the DB-backed e2e cases get minutes. A test
# that hangs must fail CI, not idle until the runner default (6 hours).
catch_discover_tests(ether_tests PROPERTIES TIMEOUT 600)
