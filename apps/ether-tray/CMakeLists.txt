qt_add_executable(ether_tray
  main.cpp
  worker.cpp
  worker.hpp)
set_target_properties(ether_tray PROPERTIES AUTOMOC ON)
target_link_libraries(ether_tray PRIVATE ether::client Qt6::Widgets)
ether_enable_warnings(ether_tray)
