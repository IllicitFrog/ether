// The project version, single-sourced from CMake's PROJECT_VERSION: etherd
// prints it, and outward-facing requests (the MusicBrainz UA) identify with
// it. A macro + inline wrapper keeps every target honest without plumbing.
#pragma once

#ifndef ETHER_VERSION
#define ETHER_VERSION "unknown"
#endif

namespace ether::core {

inline const char* version() {
    return ETHER_VERSION;
}

} // namespace ether::core
