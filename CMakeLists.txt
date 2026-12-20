cmake_minimum_required(VERSION 3.28)

project(
  ether
  VERSION 0.2.0
  DESCRIPTION "Ether — self-hosted file sync and share service"
  LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(BUILD_SHARED_LIBS OFF)

option(ETHER_BUILD_TESTS "Build the test suite" ON)

enable_language(C) # vendored blake3 is C
if(WIN32)
  enable_language(RC) # ether_tray.rc embeds the exe icon
endif()

list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)
include(ether-compiler-warnings)

# ---- Dependencies -----------------------------------------------------------

find_package(Boost CONFIG REQUIRED COMPONENTS url json system)
find_package(OpenSSL REQUIRED)
find_package(zstd CONFIG REQUIRED)
find_package(tomlplusplus CONFIG REQUIRED)

find_package(spdlog CONFIG QUIET)
if(NOT spdlog_FOUND)
  message(STATUS "spdlog not found on system — fetching it (bundled fmt)")
  include(FetchContent)
  FetchContent_Declare(
    spdlog
    GIT_REPOSITORY https://github.com/gabime/spdlog.git
    GIT_TAG main)
  FetchContent_MakeAvailable(spdlog)
endif()

find_package(pugixml CONFIG QUIET)
if(NOT pugixml_FOUND)
  message(STATUS "pugixml not found on system — fetching it")
  include(FetchContent)
  FetchContent_Declare(
    pugixml
    GIT_REPOSITORY https://github.com/zeux/pugixml.git
    GIT_TAG main)
  FetchContent_MakeAvailable(pugixml)
endif()

# ---- Vendored (submodules) ---------------------------------------------------

add_subdirectory(external/blake3/c blake3-build EXCLUDE_FROM_ALL)
if(NOT EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/external/stb/stb_image.h)
  message(
    FATAL_ERROR "stb missing — run: git submodule update --init external/stb")
endif()
message(STATUS "blake3 vendored (target: blake3)")

# ---- First-party targets ----------------------------------------------------

add_subdirectory(libs/ethercore)
add_subdirectory(libs/etherhttp)
add_subdirectory(libs/etherdb)
add_subdirectory(libs/etherauth)
add_subdirectory(libs/etherapi)
add_subdirectory(libs/etherimage)
add_subdirectory(libs/ethercontent)
add_subdirectory(libs/etherclient)
add_subdirectory(libs/etherstore)
add_subdirectory(libs/ethersync)
add_subdirectory(apps/etherd)
add_subdirectory(apps/etherctl)
add_subdirectory(apps/etherbench)

# Opt-in libFuzzer harness (clang only); see tests/CMakeLists.txt.
option(ETHER_ENABLE_FUZZING "Build the libFuzzer target (requires clang)" OFF)

find_package(
  Qt6
  COMPONENTS Widgets WebEngineWidgets WebSockets
  QUIET)
if(Qt6_FOUND)
  message(STATUS "Qt6 found — building the tray client")
  add_subdirectory(apps/ether-tray)
else()
  message(
    STATUS
      "Qt6 not found — skipping the tray client (install qt6-base qt6-webengine qt6-websockets to build it)")
endif()

if(ETHER_BUILD_TESTS)
  include(CTest)
  enable_testing()
  add_subdirectory(tests)
endif()
