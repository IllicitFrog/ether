# Shared warning configuration for first-party targets. System and vendored
# dependencies are included as SYSTEM headers, so these flags only bite code
# written in this repository.
function(ether_enable_warnings target)
  if(MSVC)
    # /utf-8: first-party sources are UTF-8 (em-dashes in UI strings) — without
    # it MSVC decodes them in the system codepage and mangles the text.
    target_compile_options(${target} PRIVATE
      /W4 /permissive- /utf-8 /w14242 /w14254 /w14263 /w14265
      /w14326 /w14826 /w14905 /w14906 /w14928)
  else()
    target_compile_options(${target} PRIVATE
      -Wall -Wextra -Wpedantic
      -Wshadow -Wnon-virtual-dtor -Wold-style-cast
      -Wcast-align -Woverloaded-virtual -Wdouble-promotion
      -Wformat=2 -Wimplicit-fallthrough -Wconversion -Wsign-conversion)
  endif()
endfunction()
