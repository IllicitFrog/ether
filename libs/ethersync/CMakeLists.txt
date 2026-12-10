find_path(PQ_INCLUDE_DIR libpq-fe.h)
find_library(PQ_LIBRARY NAMES pq)
if(NOT PQ_INCLUDE_DIR OR NOT PQ_LIBRARY)
  message(FATAL_ERROR "libpq not found — install postgresql-libs (Arch) or the vcpkg 'libpq' port")
endif()

add_library(ether_sync STATIC
  src/notifier.cpp
  src/repo.cpp
  src/routes.cpp
  src/scraper.cpp
  src/wopi.cpp)
add_library(ether::sync ALIAS ether_sync)

target_include_directories(ether_sync PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(ether_sync PUBLIC cxx_std_23)
target_include_directories(ether_sync PRIVATE ${PQ_INCLUDE_DIR})

target_link_libraries(ether_sync
  PUBLIC ether::http ether::db ether::store ether::auth ether::image
  PRIVATE ${PQ_LIBRARY})

ether_enable_warnings(ether_sync)
