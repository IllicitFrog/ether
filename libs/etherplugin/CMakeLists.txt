add_library(ether_plugin STATIC
  src/manager.cpp)
add_library(ether::plugin ALIAS ether_plugin)

target_include_directories(ether_plugin PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(ether_plugin PUBLIC cxx_std_23)

target_link_libraries(ether_plugin
  PUBLIC Scrii ether::image Boost::json
  PRIVATE spdlog::spdlog)

ether_enable_warnings(ether_plugin)
