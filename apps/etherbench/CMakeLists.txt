add_executable(etherbench main.cpp)
target_link_libraries(etherbench
  PRIVATE ether::core ether::http ether::db ether::auth ether::api ether::store ether::sync
          ether::client ether::content ether::plugin)
ether_enable_warnings(etherbench)
