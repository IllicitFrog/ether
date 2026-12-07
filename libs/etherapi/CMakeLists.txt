add_library(ether_api STATIC
  src/api.cpp)
add_library(ether::api ALIAS ether_api)

target_include_directories(ether_api PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(ether_api PUBLIC cxx_std_23)

target_link_libraries(ether_api
  PUBLIC ether::http ether::db ether::auth)

ether_enable_warnings(ether_api)
