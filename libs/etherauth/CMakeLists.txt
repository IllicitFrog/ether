find_path(ARGON2_INCLUDE_DIR argon2.h)
find_library(ARGON2_LIBRARY NAMES argon2)
if(NOT ARGON2_INCLUDE_DIR OR NOT ARGON2_LIBRARY)
  message(FATAL_ERROR "libargon2 not found — install libargon2 (Arch) or the vcpkg 'argon2' port")
endif()

add_library(ether_auth STATIC
  src/password.cpp
  src/sessions.cpp
  src/http.cpp)
add_library(ether::auth ALIAS ether_auth)

target_include_directories(ether_auth PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(ether_auth PUBLIC cxx_std_23)
target_include_directories(ether_auth PRIVATE ${ARGON2_INCLUDE_DIR})

target_link_libraries(ether_auth
  PUBLIC ether::db ether::http OpenSSL::Crypto
  PRIVATE ${ARGON2_LIBRARY})

ether_enable_warnings(ether_auth)
