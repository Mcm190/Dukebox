# Builds for 64-bit Windows on Linux, with zig. First run dukebox/tools/fetch.sh windows in the port's folder, then
#   cmake -S . -B build-win -G Ninja -DCMAKE_TOOLCHAIN_FILE=$PWD/dukebox/cmake/zig-windows.cmake
# (from the port's folder: the downloads are looked for in ./build, or in $DUKEBOX_BUILD).
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
# Kept in the cache: ninja configures again from another folder.
if(DEFINED ENV{DUKEBOX_BUILD})
  set(DUKEBOX_DOWNLOADS "$ENV{DUKEBOX_BUILD}" CACHE PATH "what tools/fetch.sh windows made")
else()
  set(DUKEBOX_DOWNLOADS "$ENV{PWD}/build" CACHE PATH "what tools/fetch.sh windows made")
endif()
set(_root "${DUKEBOX_DOWNLOADS}")
set(ENV{DUKEBOX_BUILD} "${_root}")  # for CMake's own test projects, which run elsewhere
set(_w "${_root}/zig-win")
set(CMAKE_C_COMPILER "${_w}/cc")
set(CMAKE_CXX_COMPILER "${_w}/c++")
set(CMAKE_AR "${_w}/ar" CACHE FILEPATH "" FORCE)
set(CMAKE_RANLIB "${_w}/ranlib" CACHE FILEPATH "" FORCE)
set(CMAKE_RC_COMPILER "${_w}/rc")
set(SDL3_DIR "${_root}/win-deps/SDL3/lib/cmake/SDL3" CACHE PATH "" FORCE)
set(DUKE_ZIG_DIR "${_root}/zig-windows" CACHE PATH "")
set(DUKE_WINLIB_DIR "${_root}/winlib" CACHE PATH "")
set(CMAKE_FIND_ROOT_PATH "${_root}/win-deps")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE BOTH)
