qt_add_executable(ether_tray
  chat_dialog.cpp
  chat_dialog.hpp
  main.cpp
  mainwindow.cpp
  mainwindow.hpp
  sync_dialog.cpp
  sync_dialog.hpp
  vault_dialog.cpp
  vault_dialog.hpp
  worker.cpp
  worker.hpp)
set_target_properties(ether_tray PROPERTIES AUTOMOC ON)
if(WIN32)
  # GUI subsystem (no console window behind the tray) plus the embedded icon.
  set_target_properties(ether_tray PROPERTIES WIN32_EXECUTABLE TRUE)
  target_sources(ether_tray PRIVATE ether_tray.rc)
  target_link_libraries(ether_tray PRIVATE dbghelp) # crash minidumps
endif()
target_link_libraries(ether_tray PRIVATE ether::client Qt6::Widgets Qt6::WebEngineWidgets
                                            Qt6::WebSockets)
ether_enable_warnings(ether_tray)
