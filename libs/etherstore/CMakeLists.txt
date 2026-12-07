add_library(ether_store STATIC
  src/chunker.cpp
  src/compress.cpp
  src/crypt.cpp
  src/hash.cpp
  src/object_store.cpp
  src/store.cpp)
add_library(ether::store ALIAS ether_store)

target_include_directories(ether_store PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(ether_store PUBLIC cxx_std_23)

target_link_libraries(ether_store
  PUBLIC ether::db
  PRIVATE BLAKE3::blake3 zstd::libzstd OpenSSL::Crypto)

ether_enable_warnings(ether_store)
