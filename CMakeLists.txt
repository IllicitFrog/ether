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
# Declared before the dependency section: the server-only FetchContent
# fallbacks below (pugixml, taglib, yaml-cpp, webp) are skipped for
# tray-only builds, which neither configure nor link the server stack.
option(ETHER_BUILD_SERVER
       "Build the server stack: etherd, etherctl, etherbench, their libraries"
       ON)

enable_language(C) # vendored blake3 is C

find_package(ZLIB REQUIRED) # zip reader inflates deflate entries (imports)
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
    GIT_TAG v1.x)
  FetchContent_MakeAvailable(spdlog)
endif()

# Server-stack fallbacks: only the gated server libraries reference these,
# so a tray-only configure skips the fetches entirely.
if(ETHER_BUILD_SERVER)
  find_package(pugixml CONFIG QUIET)
  if(NOT pugixml_FOUND)
    message(STATUS "pugixml not found on system — fetching it")
    include(FetchContent)
    FetchContent_Declare(
      pugixml
      GIT_REPOSITORY https://github.com/zeux/pugixml.git
      GIT_TAG master)
    FetchContent_MakeAvailable(pugixml)
  endif()
endif()

# Audio tag extraction (ID3v2 / MP4 atoms / FLAC / Ogg Vorbis-Opus, incl.
# embedded cover art) uses TagLib 2 — its XiphComment picture support is the
# 2.0 API. System copy preferred, fetch on the fallback path.
if(ETHER_BUILD_SERVER)
  find_package(TagLib CONFIG QUIET)
  if(NOT TagLib_FOUND)
    message(STATUS "taglib not found on system — fetching it")
    include(FetchContent)
    FetchContent_Declare(
      taglib
      GIT_REPOSITORY https://github.com/taglib/taglib.git
      GIT_TAG master)
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(taglib)
  endif()
endif()

# Tandoor recipe exports are YAML; the import adapter reads them with
# yaml-cpp. System copy preferred, fetch on the fallback path.
if(ETHER_BUILD_SERVER)
  find_package(yaml-cpp CONFIG QUIET)
  if(NOT yaml-cpp_FOUND)
    message(STATUS "yaml-cpp not found on system — fetching it")
    include(FetchContent)
    FetchContent_Declare(
      yaml-cpp
      GIT_REPOSITORY https://github.com/jbeder/yaml-cpp.git
      GIT_TAG master)
    set(YAML_CPP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(YAML_CPP_BUILD_TOOLS OFF CACHE BOOL "" FORCE)
    set(YAML_CPP_BUILD_CONTRIB OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(yaml-cpp)
  endif()
endif()

# Recipe imports (Recipya exports) and galleries carry WebP, which stb cannot
# decode. CMake config covers vcpkg and distros that ship one; pkg-config
# covers the rest; upstream source is the fresh-clone fallback.
if(ETHER_BUILD_SERVER)
  find_package(WebP CONFIG QUIET)
  if(TARGET WebP::webp)
    set(ETHER_WEBP_TARGET WebP::webp)
  else()
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
      pkg_check_modules(WEBP_PC QUIET IMPORTED_TARGET libwebp)
    endif()
    if(TARGET PkgConfig::WEBP_PC)
      set(ETHER_WEBP_TARGET PkgConfig::WEBP_PC)
    else()
      message(STATUS "libwebp not found on system — fetching it")
      include(FetchContent)
      FetchContent_Declare(
        libwebp
        GIT_REPOSITORY https://github.com/webmproject/libwebp.git
        GIT_TAG main)
      set(WEBP_BUILD_ANIM_UTILS OFF CACHE BOOL "" FORCE)
      set(WEBP_BUILD_CWEBP OFF CACHE BOOL "" FORCE)
      set(WEBP_BUILD_DWEBP OFF CACHE BOOL "" FORCE)
      set(WEBP_BUILD_EXTRAS OFF CACHE BOOL "" FORCE)
      set(WEBP_BUILD_LIBWEBPMUX OFF CACHE BOOL "" FORCE)
      set(WEBP_BUILD_VWEBP OFF CACHE BOOL "" FORCE)
      set(WEBP_BUILD_WEBPINFO OFF CACHE BOOL "" FORCE)
      FetchContent_MakeAvailable(libwebp)
      if(TARGET webp)
        set(ETHER_WEBP_TARGET webp)
      else()
        set(ETHER_WEBP_TARGET WebP::webp)
      endif()
    endif()
  endif()
endif()

# ---- Tray media deps ----------------------------------------------------------
# Native WebRTC calls in the tray need libdatachannel (transport) plus libopus
# and libvpx (libdatachannel packetizes but does not encode). Same three-tier
# pattern as libwebp: distro config → pkg-config → upstream source.

find_package(LibDataChannel CONFIG QUIET)
if(TARGET LibDataChannel::LibDataChannel)
  set(ETHER_RTC_TARGET LibDataChannel::LibDataChannel)
else()
  message(STATUS "libdatachannel not found on system — fetching it")
  include(FetchContent)
  FetchContent_Declare(
    libdatachannel
    GIT_REPOSITORY https://github.com/paullouisageneau/libdatachannel.git
    GIT_TAG master)
  set(NO_TESTS ON CACHE BOOL "" FORCE)
  set(NO_EXAMPLES ON CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(libdatachannel)
  set(ETHER_RTC_TARGET LibDataChannel::LibDataChannel)
endif()

find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
  pkg_check_modules(OPUS_PC QUIET IMPORTED_TARGET opus)
  pkg_check_modules(VPX_PC QUIET IMPORTED_TARGET vpx)
endif()
# CI/vcpkg trees ship the libraries without a reachable pkg-config: a plain
# find_library against CMAKE_PREFIX_PATH (the vcpkg toolchain's
# vcpkg_installed/<triplet>/lib included) covers that tier before source
# fallbacks.
if(NOT TARGET PkgConfig::OPUS_PC)
  find_library(ETHER_OPUS_LIBRARY NAMES opus)
  if(ETHER_OPUS_LIBRARY)
    if(NOT TARGET Opus::opus)
      add_library(Opus::opus UNKNOWN IMPORTED)
      set_target_properties(Opus::opus PROPERTIES IMPORTED_LOCATION "${ETHER_OPUS_LIBRARY}")
    endif()
    set(ETHER_OPUS_TARGET Opus::opus)
  else()
    message(STATUS "libopus not found on system — fetching it")
    include(FetchContent)
    FetchContent_Declare(
      opus
      GIT_REPOSITORY https://github.com/xiph/opus.git
      GIT_TAG main)
    set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
    set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
    set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(opus)
    if(NOT TARGET Opus::opus)
      add_library(Opus::opus ALIAS opus)
    endif()
    set(ETHER_OPUS_TARGET Opus::opus)
  endif()
else()
  set(ETHER_OPUS_TARGET PkgConfig::OPUS_PC)
endif()
if(NOT TARGET PkgConfig::VPX_PC)
  find_library(ETHER_VPX_LIBRARY NAMES vpx)
  if(ETHER_VPX_LIBRARY)
    # libvpx upstream has no usable CMake build: without a found library this
    # tier would once have produced an empty interface target and an unresolved
    # link. vcpkg's static port covers the CI; distro vpx covers Linux.
    if(NOT TARGET vpx)
      add_library(vpx UNKNOWN IMPORTED)
      set_target_properties(vpx PROPERTIES IMPORTED_LOCATION "${ETHER_VPX_LIBRARY}")
    endif()
    set(ETHER_VPX_TARGET vpx)
  else()
    message(STATUS "libvpx not found on system — fetching it")
    include(FetchContent)
    FetchContent_Declare(
      libvpx
      GIT_REPOSITORY https://github.com/webmproject/libvpx.git
      GIT_TAG main)
    set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(ENABLE_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(ENABLE_TOOLS OFF CACHE BOOL "" FORCE)
    set(ENABLE_DOCS OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(libvpx)
    if(NOT TARGET vpx)
      add_library(vpx INTERFACE)
    endif()
    set(ETHER_VPX_TARGET vpx)
  endif()
else()
  set(ETHER_VPX_TARGET PkgConfig::VPX_PC)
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
add_subdirectory(libs/ethercontent)
add_subdirectory(libs/etherclient)
if(ETHER_BUILD_SERVER)
  add_subdirectory(libs/etherhttp)
  add_subdirectory(libs/etherdb)
  add_subdirectory(libs/etherauth)
  add_subdirectory(libs/etherapi)
  add_subdirectory(libs/etheraudio)
  add_subdirectory(libs/etherimage)
  add_subdirectory(libs/etherstore)
  add_subdirectory(libs/ethersync)
  add_subdirectory(apps/etherd)
  add_subdirectory(apps/etherctl)
  add_subdirectory(apps/etherbench)
endif()

# Opt-in libFuzzer harness (clang only); see tests/CMakeLists.txt.
option(ETHER_ENABLE_FUZZING "Build the libFuzzer target (requires clang)" OFF)

find_package(
  Qt6
  COMPONENTS Widgets WebEngineWidgets WebSockets Multimedia Svg
  QUIET)
if(Qt6_FOUND)
  message(STATUS "Qt6 found — building the tray client")
  add_subdirectory(apps/ether-tray)
else()
  message(
    STATUS
      "Qt6 not found — skipping the tray client (install qt6-base qt6-svg qt6-webengine qt6-websockets to build it)"
  )
endif()

if(ETHER_BUILD_TESTS)
  include(CTest)
  enable_testing()
  add_subdirectory(tests)
endif()
