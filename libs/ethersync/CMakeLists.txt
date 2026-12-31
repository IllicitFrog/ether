find_path(PQ_INCLUDE_DIR libpq-fe.h)
find_library(PQ_LIBRARY NAMES pq)
if(NOT PQ_INCLUDE_DIR OR NOT PQ_LIBRARY)
  message(FATAL_ERROR "libpq not found — install postgresql-libs (Arch) or the vcpkg 'libpq' port")
endif()

add_library(ether_sync STATIC
  src/notifier.cpp
  src/repo.cpp
  src/repo_audio.cpp
  src/repo_board.cpp
  src/repo_calendar.cpp
  src/repo_chat.cpp
  src/repo_social.cpp
  src/repo_collab.cpp
  src/repo_feeds.cpp
  src/repo_files.cpp
  src/repo_notes.cpp
  src/repo_notifications.cpp
  src/repo_office.cpp
  src/repo_recipes.cpp
  src/repo_contacts.cpp
  src/repo_shared.cpp
  src/routes.cpp
  src/routes_admin.cpp
  src/routes_dr.cpp
  src/routes_backup.cpp
  src/routes_audio.cpp
  src/routes_board.cpp
  src/routes_calendar.cpp
  src/routes_chat.cpp
  src/routes_client.cpp
  src/routes_collab.cpp
  src/routes_proxy.cpp
  src/routes_social.cpp
  src/routes_detail.cpp
  src/routes_feeds.cpp
  src/routes_notes.cpp
  src/routes_files.cpp
  src/routes_recipes.cpp
  src/routes_contacts.cpp
  src/routes_vault.cpp
  src/federation.cpp
  src/feeds_parse.cpp
  src/scraper.cpp
  src/backup.cpp
  src/wopi.cpp
  src/jwt.cpp
  src/zip.cpp
  src/recipes_bundle.cpp)
add_library(ether::sync ALIAS ether_sync)

target_include_directories(ether_sync PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(ether_sync PUBLIC cxx_std_23)
target_include_directories(ether_sync PRIVATE ${PQ_INCLUDE_DIR})

target_link_libraries(ether_sync
  PUBLIC ether::core ether::http ether::db ether::store ether::auth ether::image ether::audio
  PRIVATE ether::api OpenSSL::Crypto ${PQ_LIBRARY} pugixml::pugixml yaml-cpp::yaml-cpp ZLIB::ZLIB)

ether_enable_warnings(ether_sync)
