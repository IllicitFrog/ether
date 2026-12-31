# Static vcpkg libraries with the dynamic CRT: the tray links /MD (CMake's
# default MSVC runtime) while the datachannel DLL's import lib ships static
# std::vector<std::byte> members that collide with our own instantiations
# (LNK2005 storm) — baking the dependencies in statically folds those via
# COMDAT instead. The stock x64-windows triplet hardcodes dynamic linkage,
# which is why this overlay exists; point VCPKG_OVERLAY_TRIPLETS here and
# pass -DVCPKG_TARGET_TRIPLET=x64-ether.
set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_CMAKE_SYSTEM_NAME "")
