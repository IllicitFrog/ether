qt_add_executable(ether_tray
  audio_codec.hpp
  call_manager.cpp
  call_manager.hpp
  call_ring_popup.cpp
  call_ring_popup.hpp
  call_view.cpp
  call_view.hpp
  chat_dialog.cpp
  chat_dialog.hpp
  contacts_dialog.cpp
  contacts_dialog.hpp
  main.cpp
  mainwindow.cpp
  mainwindow.hpp
  notes_dialog.cpp
  notes_dialog.hpp
  share_picker.cpp
  share_picker.hpp
  sync_dialog.cpp
  sync_dialog.hpp
  unlock_prompt.hpp
  vault_dialog.cpp
  vault_dialog.hpp
  video_codec.hpp
  vp8_rtp.hpp
  worker.cpp
  worker.hpp)
set_target_properties(ether_tray PROPERTIES AUTOMOC ON)
# The tray compares this against the connected server's version to warn
# when it is out of date.
target_compile_definitions(ether_tray PRIVATE ETHER_VERSION="${PROJECT_VERSION}")
if(APPLE)
  # QtWebEngine spawns Chromium helper processes and refuses to run outside
  # an app bundle. CI generates packaging/macos/ether.icns from ether.ico
  # before configuring; a local mac build without it just gets no icon.
  set(icns ${CMAKE_CURRENT_SOURCE_DIR}/../../packaging/macos/ether.icns)
  if(EXISTS ${icns})
    target_sources(ether_tray PRIVATE ${icns})
    set_source_files_properties(${icns} PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
  endif()
  # Camera and mic capture is TCC-gated on macOS 10.14+: without usage
  # strings the OS kills the process at first access, so calls need them.
  set_target_properties(ether_tray PROPERTIES
    MACOSX_BUNDLE TRUE
    MACOSX_BUNDLE_BUNDLE_NAME "Ether Tray"
    MACOSX_BUNDLE_GUI_IDENTIFIER "com.ether.ether-tray"
    MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
    MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
    MACOSX_BUNDLE_ICON_FILE "ether.icns"
    MACOSX_BUNDLE_INFO_PLIST ${CMAKE_CURRENT_SOURCE_DIR}/mac-Info.plist.in)
  target_link_libraries(ether_tray PRIVATE "-framework CoreGraphics") # TCC preflight
endif()
if(WIN32)
  # GUI subsystem (no console window behind the tray) plus the embedded icon.
  set_target_properties(ether_tray PROPERTIES WIN32_EXECUTABLE TRUE)
  target_sources(ether_tray PRIVATE ether_tray.rc)
  target_link_libraries(ether_tray PRIVATE dbghelp) # crash minidumps
endif()
if(MSVC)
  # The call stack pulls in rtc + Asio headers heavy enough to hit the same
  # COFF section limit etherclient's http.cpp did.
  target_compile_options(ether_tray PRIVATE /bigobj)
endif()
target_link_libraries(ether_tray PRIVATE ether::client Qt6::Widgets Qt6::WebEngineWidgets
                                         Qt6::WebSockets Qt6::Multimedia Qt6::Svg
                                         ${ETHER_RTC_TARGET} ${ETHER_OPUS_TARGET}
                                         ${ETHER_VPX_TARGET})
ether_enable_warnings(ether_tray)
