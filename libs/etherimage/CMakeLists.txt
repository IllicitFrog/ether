add_library(ether_image STATIC
  src/image.cpp
  src/stb_impl.cpp)
add_library(ether::image ALIAS ether_image)

target_include_directories(ether_image
  PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include
  PRIVATE ${PROJECT_SOURCE_DIR}/external/stb
          $<BUILD_INTERFACE:${PROJECT_SOURCE_DIR}/external/stb/deprecated>)
# WebP decode for make_thumbnail (stb cannot read the format); the test
# fixture links the same target for its WebPEncodeRGBA-based sample images.
target_link_libraries(ether_image PRIVATE ${ETHER_WEBP_TARGET})
target_compile_features(ether_image PUBLIC cxx_std_23)
# stb implementation noise is contained by pragmas inside stb_impl.cpp
set_source_files_properties(src/stb_impl.cpp PROPERTIES COMPILE_OPTIONS "-w")

ether_enable_warnings(ether_image)
