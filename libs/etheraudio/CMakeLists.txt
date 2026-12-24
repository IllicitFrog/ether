add_library(ether_audio STATIC
  src/audio.cpp)
add_library(ether::audio ALIAS ether_audio)

target_include_directories(ether_audio
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(ether_audio PUBLIC cxx_std_23)
# TagLib 2 is the floor (XiphComment picture support is the 2.0 API); the
# root build fetches a fallback when no system copy exists.
target_link_libraries(ether_audio PUBLIC TagLib::tag)

ether_enable_warnings(ether_audio)
