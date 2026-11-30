# OpenGP Quest's native side: the repository's CMake project, cross-compiled for arm64 Android,
# with the game as libmain.so (games/CMakeLists.txt) plus the Android shell and the OpenXR layer.
cmake_minimum_required(VERSION 3.25)
project(opengp_quest LANGUAGES C CXX)

get_filename_component(OPENGP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../../../.." ABSOLUTE)

# The recompiler and glslang run on this machine (built in build/host, android/README.md).
if(NOT OPENGP_HOST_GEKKORECOMP OR NOT EXISTS "${OPENGP_HOST_GEKKORECOMP}")
  message(FATAL_ERROR "No host gekkorecomp at '${OPENGP_HOST_GEKKORECOMP}': build build/host first (android/README.md)")
endif()
if(NOT OPENGP_GLSLANG OR NOT EXISTS "${OPENGP_GLSLANG}")
  message(FATAL_ERROR "No host glslang at '${OPENGP_GLSLANG}': build build/host first (android/README.md)")
endif()

set(OPENGP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(OPENGP_BUILD_GAMES ON CACHE BOOL "" FORCE)
set(OPENGP_BUILD_VIDEO ON CACHE BOOL "" FORCE)

find_package(OpenXR REQUIRED CONFIG)

set(OPENGP_ANDROID_SOURCES
  ${CMAKE_CURRENT_SOURCE_DIR}/android_main.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/xr_layer.cpp)
set(OPENGP_ANDROID_LIBS OpenXR::openxr_loader EGL GLESv3 android log)

add_subdirectory(${OPENGP_ROOT} opengp)
