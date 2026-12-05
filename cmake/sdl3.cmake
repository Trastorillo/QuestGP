# SDL3, for the window, sound, controllers and webcams: an installed package
# if there is one, else the pinned release (always for the installer package,
# which ships it as a static library).
include(FetchContent)
if(NOT OPENGP_PACKAGE)
  find_package(SDL3 3.2 CONFIG QUIET GLOBAL)
endif()
if(NOT SDL3_FOUND)
  if(ANDROID)
    # Android: libSDL3.so, which SDL's Java activity loads first (its
    # JNI_OnLoad would be dropped from a static library).
    set(SDL_SHARED ON CACHE BOOL "" FORCE)
    set(SDL_STATIC OFF CACHE BOOL "" FORCE)
  else()
    set(SDL_SHARED OFF CACHE BOOL "" FORCE)
    set(SDL_STATIC ON CACHE BOOL "" FORCE)
  endif()
  set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
  set(SDL_TESTS OFF CACHE BOOL "" FORCE)
  set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(SDL3
    URL https://github.com/libsdl-org/SDL/releases/download/release-3.4.16/SDL3-3.4.16.tar.gz
    URL_HASH SHA256=7322236cd12090c3eb40b9728be4d49c76f66ad17d04369584d4ecad5cf77c68
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  FetchContent_MakeAvailable(SDL3)
  # The Vulkan pipelines kept on disk (cmake/sdl3_pipeline_cache.cmake).
  set(SDL3_VULKAN_SOURCE "${sdl3_SOURCE_DIR}/src/gpu/vulkan/SDL_gpu_vulkan.c")
  include(${CMAKE_CURRENT_LIST_DIR}/sdl3_pipeline_cache.cmake)
  # The headset: textures on AHardwareBuffers (cmake/sdl3_ahb.cmake), the
  # eyes' pictures shared with the OpenXR layer's GLES without a copy.
  if(ANDROID)
    include(${CMAKE_CURRENT_LIST_DIR}/sdl3_ahb.cmake)
  endif()
endif()
