qt_add_executable(ether_tray
  admin_page.cpp
  admin_page.hpp
  board_page.cpp
  board_page.hpp
  browser_page.cpp
  browser_page.hpp
  groups_page.cpp
  groups_page.hpp
  main.cpp
  mainwindow.cpp
  mainwindow.hpp
  photos_page.cpp
  photos_page.hpp
  settings_page.cpp
  settings_page.hpp
  sync_page.cpp
  sync_page.hpp
  worker.cpp
  worker.hpp)
set_target_properties(ether_tray PROPERTIES AUTOMOC ON)
target_link_libraries(ether_tray PRIVATE ether::client Qt6::Widgets)
ether_enable_warnings(ether_tray)
