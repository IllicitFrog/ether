add_executable(etherctl main.cpp)
target_link_libraries(etherctl PRIVATE ether::client)
ether_enable_warnings(etherctl)

install(TARGETS etherctl RUNTIME DESTINATION bin)
