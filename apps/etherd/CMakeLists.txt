add_executable(etherd main.cpp)
target_compile_definitions(etherd PRIVATE ETHER_VERSION="${PROJECT_VERSION}")
target_link_libraries(etherd PRIVATE ether::core ether::api ether::store ether::sync Boost::headers Boost::system Boost::url
                                    Boost::json OpenSSL::SSL OpenSSL::Crypto spdlog::spdlog)
ether_enable_warnings(etherd)
