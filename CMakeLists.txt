cmake_minimum_required(VERSION 3.16)
# The version lives in VERSION (also read by plugin/Makefile).
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/VERSION" VDRFE_RELEASE LIMIT_COUNT 1)
project(vdr-mpvfe VERSION ${VDRFE_RELEASE} LANGUAGES CXX)
# Builds from git name the commit too ("0.1.0 (v0.1.0-3-gabc1234)").
set(VDRFE_VERSION_STRING "${PROJECT_VERSION}")
find_package(Git QUIET)
if(GIT_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git")
  execute_process(COMMAND "${GIT_EXECUTABLE}" describe --tags --always --dirty
                  WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
                  OUTPUT_VARIABLE VDRFE_GIT OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  if(VDRFE_GIT AND NOT VDRFE_GIT STREQUAL "v${PROJECT_VERSION}")
    set(VDRFE_VERSION_STRING "${PROJECT_VERSION} (${VDRFE_GIT})")
  endif()
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(VDRFE_BUILD_TESTS "Build unit tests" ON)
option(VDRFE_BUILD_CLIENT "Build the mpv based client (needs libmpv)" ON)
option(VDRFE_SANITIZE "Build with address/undefined sanitizers" OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

if(MSVC)
  add_compile_options(/W4 /utf-8)
else()
  add_compile_options(-Wall -Wextra -Wno-unused-parameter)
endif()

if(VDRFE_SANITIZE AND NOT MSVC)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

find_package(Threads REQUIRED)

# ---------------------------------------------------------------- core
# Protocol logic without I/O; unit tested.
add_library(vdrfe_core STATIC
  src/core/osd_command.cpp
  src/core/rle.cpp
  src/core/osd_compositor.cpp
  src/core/quantize.cpp
  src/core/stream_parsers.cpp
  src/core/ts_psi.cpp
  src/core/ts_retime.cpp
  src/core/silent_audio.cpp
  src/core/h264_renumber.cpp
  src/core/keymap.cpp
  src/core/session.cpp
)
target_include_directories(vdrfe_core PUBLIC src/core)
target_link_libraries(vdrfe_core PUBLIC Threads::Threads)

# ---------------------------------------------------------------- net
add_library(vdrfe_net STATIC
  src/net/socket.cpp
  src/net/connection.cpp
  src/net/discovery.cpp
)
target_include_directories(vdrfe_net PUBLIC src/net)
target_link_libraries(vdrfe_net PUBLIC vdrfe_core)
if(WIN32)
  target_link_libraries(vdrfe_net PUBLIC ws2_32)
  target_compile_definitions(vdrfe_net PUBLIC _WIN32_WINNT=0x0601 WIN32_LEAN_AND_MEAN)
endif()

# ---------------------------------------------------------------- client
if(VDRFE_BUILD_CLIENT)
  find_package(PkgConfig QUIET)
  # Not on Windows: MSYS2's pkg-config reports MSYS paths (/ucrt64/include)
  # that a native CMake cannot use; the search below finds libmpv there.
  if(PkgConfig_FOUND AND NOT WIN32)
    pkg_check_modules(MPV IMPORTED_TARGET mpv>=2.2)
  endif()
  # Homebrew (macOS): mpv.pc requires libarchive, which is keg-only and so
  # not on the pkg-config path. pkg-config then reports mpv's version but no
  # flags, and MPV_FOUND is set with nothing to link: search instead.
  if(MPV_FOUND AND MPV_LINK_LIBRARIES)
    set(VDRFE_MPV_TARGET PkgConfig::MPV)
  else()
    # e.g. Windows with the mpv-dev package: -DMPV_DIR=C:/mpv-dev,
    # or macOS with Homebrew's mpv but no pkg-config
    set(MPV_SEARCH_HINTS ${MPV_DIR})
    if(APPLE)
      list(APPEND MPV_SEARCH_HINTS /opt/homebrew /usr/local)
    endif()
    find_path(MPV_INCLUDE_DIR mpv/client.h HINTS ${MPV_SEARCH_HINTS} PATH_SUFFIXES include)
    find_library(MPV_LIBRARY NAMES mpv libmpv mpv-2 HINTS ${MPV_SEARCH_HINTS} PATH_SUFFIXES lib)
    if(NOT MPV_INCLUDE_DIR OR NOT MPV_LIBRARY)
      message(FATAL_ERROR "libmpv not found (install libmpv-dev or set MPV_DIR)")
    endif()
    add_library(mpv_imported UNKNOWN IMPORTED)
    set_target_properties(mpv_imported PROPERTIES
      IMPORTED_LOCATION ${MPV_LIBRARY}
      INTERFACE_INCLUDE_DIRECTORIES ${MPV_INCLUDE_DIR})
    set(VDRFE_MPV_TARGET mpv_imported)
  endif()

  add_executable(vdr-mpvfe
    src/app/main.cpp
    src/app/options.cpp
    src/app/mpv_player.cpp
    src/app/stream_buffer.cpp
  )
  target_include_directories(vdr-mpvfe PRIVATE src/app)
  target_link_libraries(vdr-mpvfe PRIVATE vdrfe_core vdrfe_net ${VDRFE_MPV_TARGET})
  if(APPLE)
    # mpv's window needs the Cocoa event loop on the main thread
    enable_language(OBJCXX)
    target_sources(vdr-mpvfe PRIVATE src/app/macos_app.mm)
    set_source_files_properties(src/app/macos_app.mm PROPERTIES COMPILE_OPTIONS -fobjc-arc)
    target_link_libraries(vdr-mpvfe PRIVATE "-framework AppKit")
  endif()
  target_compile_definitions(vdr-mpvfe PRIVATE VDRFE_VERSION="${VDRFE_VERSION_STRING}")
  install(TARGETS vdr-mpvfe RUNTIME DESTINATION bin)
endif()

# ---------------------------------------------------------------- tests
if(VDRFE_BUILD_TESTS)
  enable_testing()
  # offline trick play retiming check (see tools/retime_file.cpp)
  add_executable(vdrfe_retime_file tools/retime_file.cpp)
  target_link_libraries(vdrfe_retime_file PRIVATE vdrfe_core)
  add_executable(vdrfe_tests
    tests/test_main.cpp
    tests/test_rle.cpp
    tests/test_osd.cpp
    tests/test_parsers.cpp
    tests/test_ts_psi.cpp
    tests/test_keymap.cpp
    tests/test_session.cpp
    tests/test_retime.cpp
    tests/test_h264_renumber.cpp
    tests/test_stream_buffer.cpp
    tests/test_shown_stream.cpp
    tests/test_options.cpp
    tests/test_plugin_clock.cpp
    tests/test_plugin_header.cpp
    tests/test_quantize.cpp
    src/app/stream_buffer.cpp
    src/app/options.cpp
    plugin/clock.cpp
  )
  target_include_directories(vdrfe_tests PRIVATE tests src/app plugin)
  target_link_libraries(vdrfe_tests PRIVATE vdrfe_core)
  add_test(NAME unit COMMAND vdrfe_tests)

  # End-to-end test against the mock server (needs python3, ffmpeg, libmpv)
  find_package(Python3 COMPONENTS Interpreter)
  find_program(FFMPEG_EXECUTABLE ffmpeg)
  if(VDRFE_BUILD_CLIENT AND Python3_Interpreter_FOUND AND FFMPEG_EXECUTABLE AND NOT WIN32)
    add_test(NAME integration
      COMMAND Python3::Interpreter ${CMAKE_SOURCE_DIR}/testbench/run_integration.py
              $<TARGET_FILE:vdr-mpvfe> ${CMAKE_BINARY_DIR}/testmedia)
    set_tests_properties(integration PROPERTIES TIMEOUT 480)
  endif()
endif()
