add_library(ether_content STATIC
  src/chunker.cpp
  src/compress.cpp
  src/hash.cpp)
add_library(ether::content ALIAS ether_content)

target_include_directories(ether_content PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(ether_content PUBLIC cxx_std_23)

target_link_libraries(ether_content PUBLIC BLAKE3::blake3 zstd::libzstd)

ether_enable_warnings(ether_content)
