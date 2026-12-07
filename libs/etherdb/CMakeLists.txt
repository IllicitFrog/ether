find_path(PQ_INCLUDE_DIR libpq-fe.h)
find_library(PQ_LIBRARY NAMES pq)
if(NOT PQ_INCLUDE_DIR OR NOT PQ_LIBRARY)
  message(FATAL_ERROR "libpq not found — install postgresql-libs (Arch) or the vcpkg 'libpq' port")
endif()

add_library(ether_db STATIC
  src/pool.cpp)
add_library(ether::db ALIAS ether_db)

target_include_directories(ether_db PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(ether_db PUBLIC cxx_std_23)
target_include_directories(ether_db PRIVATE ${PQ_INCLUDE_DIR})

target_link_libraries(ether_db
  PUBLIC Boost::headers Boost::system
  PRIVATE ${PQ_LIBRARY})

list(APPEND CMAKE_MODULE_PATH ${PROJECT_SOURCE_DIR}/cmake)
include(embed_migrations)
ether_embed_migrations(ether_db "${PROJECT_SOURCE_DIR}/db/migrations")

ether_enable_warnings(ether_db)
