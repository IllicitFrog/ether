add_library(ether_core STATIC
  src/config.cpp
  src/log.cpp)
add_library(ether::core ALIAS ether_core)

target_include_directories(ether_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(ether_core PUBLIC cxx_std_23)
# version.hpp reads it; PUBLIC so etherd and the sync lib see it too.
target_compile_definitions(ether_core PUBLIC ETHER_VERSION="${PROJECT_VERSION}")

target_link_libraries(ether_core
  PUBLIC tomlplusplus::tomlplusplus Boost::url
  PRIVATE spdlog::spdlog)

ether_enable_warnings(ether_core)
