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
