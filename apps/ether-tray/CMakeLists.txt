qt_add_executable(ether_tray
  browser_page.cpp
  browser_page.hpp
  gallery_page.cpp
  groups_page.cpp
  gallery_page.hpp
  groups_page.hpp
  main.cpp
  mainwindow.cpp
  mainwindow.hpp
  sync_page.cpp
  sync_page.hpp
  worker.cpp
  worker.hpp)
set_target_properties(ether_tray PROPERTIES AUTOMOC ON)
target_link_libraries(ether_tray PRIVATE ether::client Qt6::Widgets)
ether_enable_warnings(ether_tray)
