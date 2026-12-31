add_library(ether_client STATIC
  src/api.cpp
  src/chat_crypto.cpp
  src/config.cpp
  src/http.cpp
  src/sync.cpp
  src/vault_crypto.cpp)
add_library(ether::client ALIAS ether_client)

target_include_directories(ether_client PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(ether_client PUBLIC cxx_std_23)

find_package(Boost CONFIG REQUIRED COMPONENTS headers json)
target_link_libraries(ether_client
  PUBLIC ether::content Boost::headers Boost::json OpenSSL::SSL OpenSSL::Crypto
         tomlplusplus::tomlplusplus)
ether_enable_warnings(ether_client)

# http.cpp instantiates enough Asio templates to blow MSVC's COFF section
# limit; /bigobj raises the ceiling. C4996 is the "unsafe CRT" nag on
# getenv/_wopen — the alternatives (_dupenv_s) are allocation-prone and
# strictly worse here, so the pedantry is scoped off for this target.
if(MSVC)
  target_compile_options(ether_client PRIVATE /bigobj)
  target_compile_definitions(ether_client PRIVATE _CRT_SECURE_NO_WARNINGS)
endif()
