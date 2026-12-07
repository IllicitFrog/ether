add_executable(etherd main.cpp)
target_compile_definitions(etherd PRIVATE ETHER_VERSION="${PROJECT_VERSION}")
target_link_libraries(etherd PRIVATE ether::core Boost::headers spdlog::spdlog)
ether_enable_warnings(etherd)
