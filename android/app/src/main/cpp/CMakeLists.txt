# OpenGP Quest's native side: the repository's CMake project, cross-compiled for arm64 Android.
#   libopengp_xr.so  the headset layer (OpenXR), the game selector and the Android glue
#   libmkgp2.so, libmkgp1.so  the games (games/CMakeLists.txt), each with its own runtime
#   libmain.so  SDL's entry point: sets up, lets the player choose, loads the game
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

set(OPENGP_ANDROID_LIBS opengp_xr android log)

add_subdirectory(${OPENGP_ROOT} opengp)

add_library(opengp_xr SHARED
  ${CMAKE_CURRENT_SOURCE_DIR}/xr_layer.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/reproj.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/android_glue.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/game_select.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/ui_canvas.cpp)
target_link_libraries(opengp_xr PRIVATE SDL3::SDL3 OpenXR::openxr_loader EGL GLESv3 android log)
target_compile_options(opengp_xr PRIVATE -Wno-missing-field-initializers)
target_include_directories(opengp_xr PRIVATE ${OPENGP_ROOT}/runtime)

add_library(main SHARED ${CMAKE_CURRENT_SOURCE_DIR}/android_main.cpp)
target_link_libraries(main PRIVATE opengp_xr SDL3::SDL3 log dl)
