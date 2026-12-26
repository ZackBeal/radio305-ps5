# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 ZackBeal
cmake_minimum_required(VERSION 3.20)
project(radio305 CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Host build:  cmake -B build-host && cmake --build build-host
# PS5 build:   ${PS5_PAYLOAD_SDK}/bin/prospero-cmake -B build-ps5 && cmake --build build-ps5
#              (SDK v0.50; the toolchain sets PS5=TRUE, which turns on SR_PS5)
# Version string for the startup log: git describe at configure time ("unknown" without git).
execute_process(COMMAND git describe --tags --always --dirty
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR}
  OUTPUT_VARIABLE SR_VERSION OUTPUT_STRIP_TRAILING_WHITESPACE
  RESULT_VARIABLE _sr_git_result ERROR_QUIET)
if(NOT _sr_git_result EQUAL 0 OR NOT SR_VERSION)
  set(SR_VERSION "unknown")
endif()

option(SR_WITH_TLS "HTTPS for album art of local songs (needs third_party/mbedtls: scripts/fetch-mbedtls.sh)" ON)
option(SR_PS5 "Target PS5" ${PS5})

# Reproducible builds: no absolute source paths in the binaries (mbedTLS's __FILE__ in asserts
# would carry the build machine's home directory), and a build ID that is a hash of the output
# instead of a random UUID. Before every target, so mbedTLS gets it too.
add_compile_options(-ffile-prefix-map=${CMAKE_SOURCE_DIR}/=)
if(SR_PS5)
  add_link_options(-Wl,--build-id=md5)
endif()

# The signature table of the game version this build supports, compiled in (src/game/sigs/;
# a gta6-sigs.txt on the console still overrides it). Only addresses and live checks, no game code.
set(SR_BUILTIN_SIGS_FILE PPSA38500-01.002.001.txt)
set(SR_BUILTIN_SIGS_NAME "PPSA38500 01.002.001")
file(READ ${CMAKE_SOURCE_DIR}/src/game/sigs/${SR_BUILTIN_SIGS_FILE} SR_BUILTIN_SIGS_TEXT)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS src/game/sigs/${SR_BUILTIN_SIGS_FILE})
configure_file(src/game/sigs/builtin_sigs.cpp.in ${CMAKE_BINARY_DIR}/generated/builtin_sigs.cpp @ONLY)
set(SR_BUILTIN_SIGS_SRC ${CMAKE_BINARY_DIR}/generated/builtin_sigs.cpp)

add_executable(radio305-core
  ${SR_BUILTIN_SIGS_SRC}
  src/main.cpp
  src/config.cpp
  src/source/test_sources.cpp
  src/source/net_source.cpp
  src/source/soloist_link.cpp
  src/net/http.cpp
  src/net/tls.cpp
  src/source/audio_decoder.cpp
  src/source/decoders_impl.c
  src/source/music_library.cpp
  src/source/file_player.cpp
  src/source/station_switch.cpp
  src/source/embedded_art.cpp
  src/art/cover_art.cpp
  src/art/bc7.cpp
  src/art/no_artwork.cpp
  src/art/online_cover.cpp
  src/audio/pcm_pipeline.cpp
  src/sink/sinks.cpp
  src/platform/platform.cpp
  src/game/ps5_game_memory.cpp
  src/sink/native_sink.cpp
  src/game/ps5_game_kernel.cpp
  src/game/block_mapper.cpp
  src/game/sig_values.cpp
  src/game/no_track.cpp
  src/game/text_store.cpp
  src/game/track_info.cpp
  src/game/song_line.cpp
  src/game/station_takeover.cpp
  src/game/wheel_refresh.cpp
  src/game/station_icon.cpp
)
target_include_directories(radio305-core PRIVATE src)
target_compile_definitions(radio305-core PRIVATE SR_VERSION="${SR_VERSION}")
find_package(Threads REQUIRED)
target_link_libraries(radio305-core PRIVATE Threads::Threads)

if(SR_PS5)
  # Read-only check of the GTA VI signature table against the running game (docs/history/native-radio-plan.md)
  add_executable(radio-probe tools/radio-probe/probe.cpp src/game/ps5_game_memory.cpp src/game/no_track.cpp
    src/game/track_info.cpp src/game/text_store.cpp src/art/bc7.cpp src/platform/platform.cpp)
  target_include_directories(radio-probe PRIVATE src)
  target_compile_definitions(radio-probe PRIVATE SR_PS5=1)
  set_target_properties(radio-probe PROPERTIES SUFFIX ".elf")
  target_link_libraries(radio-probe PRIVATE kernel)

  target_compile_definitions(radio305-core PRIVATE SR_PS5=1)
  set_target_properties(radio305-core PROPERTIES SUFFIX ".elf")
  # libkernel provides sceKernelSendNotificationRequest
  target_link_libraries(radio305-core PRIVATE kernel SceNetCtl)
endif()

if(SR_WITH_TLS)
  # mbedTLS 3.6.8 LTS (pinned: scripts/fetch-mbedtls.sh checks the release tarball's SHA-256),
  # static, no programs/tests.
  if(NOT EXISTS ${CMAKE_SOURCE_DIR}/third_party/mbedtls/include/mbedtls/build_info.h)
    message(FATAL_ERROR "third_party/mbedtls is missing: run scripts/fetch-mbedtls.sh (or -DSR_WITH_TLS=OFF)")
  endif()
  set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
  set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
  set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
  set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
  set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)
  set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
  set(GEN_FILES OFF CACHE BOOL "" FORCE)
  add_subdirectory(third_party/mbedtls mbedtls EXCLUDE_FROM_ALL)
  target_compile_definitions(radio305-core PRIVATE SR_WITH_TLS=1)
  target_link_libraries(radio305-core PRIVATE mbedtls mbedx509 mbedcrypto)
endif()


if(NOT SR_PS5)
enable_testing()
add_executable(pipeline_test tests/pipeline_test.cpp src/audio/pcm_pipeline.cpp)
target_include_directories(pipeline_test PRIVATE src)
target_link_libraries(pipeline_test PRIVATE Threads::Threads)
add_test(NAME pipeline COMMAND pipeline_test)

add_executable(net_source_test tests/net_source_test.cpp src/source/net_source.cpp src/audio/pcm_pipeline.cpp
  src/art/cover_art.cpp src/platform/platform.cpp)
target_include_directories(net_source_test PRIVATE src)
target_link_libraries(net_source_test PRIVATE Threads::Threads)
add_test(NAME net_source COMMAND net_source_test)
set_tests_properties(net_source PROPERTIES TIMEOUT 30)

add_executable(native_sink_test tests/native_sink_test.cpp src/config.cpp src/sink/native_sink.cpp src/game/sig_values.cpp ${SR_BUILTIN_SIGS_SRC} src/game/block_mapper.cpp
  src/game/station_takeover.cpp src/game/no_track.cpp src/game/text_store.cpp src/game/wheel_refresh.cpp
  src/game/track_info.cpp src/game/song_line.cpp
  src/game/station_icon.cpp src/art/bc7.cpp src/art/cover_art.cpp src/art/no_artwork.cpp
  src/audio/pcm_pipeline.cpp src/platform/platform.cpp)
target_include_directories(native_sink_test PRIVATE src)
target_link_libraries(native_sink_test PRIVATE Threads::Threads)
add_test(NAME native_sink COMMAND native_sink_test)

# The same with the game at an address that a console with a random one gave it.
add_executable(native_sink_moved_test tests/native_sink_test.cpp src/config.cpp src/sink/native_sink.cpp src/game/sig_values.cpp ${SR_BUILTIN_SIGS_SRC} src/game/block_mapper.cpp
  src/game/station_takeover.cpp src/game/no_track.cpp src/game/text_store.cpp src/game/wheel_refresh.cpp
  src/game/track_info.cpp src/game/song_line.cpp
  src/game/station_icon.cpp src/art/bc7.cpp src/art/cover_art.cpp src/art/no_artwork.cpp
  src/audio/pcm_pipeline.cpp src/platform/platform.cpp)
target_include_directories(native_sink_moved_test PRIVATE src)
target_link_libraries(native_sink_moved_test PRIVATE Threads::Threads)
add_test(NAME native_sink_moved COMMAND native_sink_moved_test)
target_compile_definitions(native_sink_moved_test PRIVATE TEST_IMAGE_BASE=0x6234000)

add_executable(no_track_test tests/no_track_test.cpp src/game/no_track.cpp)
target_include_directories(no_track_test PRIVATE src)
add_test(NAME no_track COMMAND no_track_test)

add_executable(station_takeover_test tests/station_takeover_test.cpp src/game/station_takeover.cpp src/game/no_track.cpp
  src/game/text_store.cpp src/game/track_info.cpp src/game/song_line.cpp src/platform/platform.cpp)
target_include_directories(station_takeover_test PRIVATE src)
add_test(NAME station_takeover COMMAND station_takeover_test)

add_executable(song_line_test tests/song_line_test.cpp src/game/song_line.cpp src/game/track_info.cpp
  src/game/station_takeover.cpp src/game/no_track.cpp src/game/text_store.cpp src/platform/platform.cpp)
target_include_directories(song_line_test PRIVATE src)
add_test(NAME song_line COMMAND song_line_test)

add_executable(wheel_refresh_test tests/wheel_refresh_test.cpp src/game/wheel_refresh.cpp src/platform/platform.cpp)
target_include_directories(wheel_refresh_test PRIVATE src)
add_test(NAME wheel_refresh COMMAND wheel_refresh_test)

add_executable(station_icon_test tests/station_icon_test.cpp src/game/station_icon.cpp src/platform/platform.cpp)
target_include_directories(station_icon_test PRIVATE src)
add_test(NAME station_icon COMMAND station_icon_test)

add_executable(track_info_test tests/track_info_test.cpp src/game/track_info.cpp)
target_include_directories(track_info_test PRIVATE src)
add_test(NAME track_info COMMAND track_info_test)

add_executable(embedded_art_test tests/embedded_art_test.cpp src/source/embedded_art.cpp)
target_include_directories(embedded_art_test PRIVATE src)
add_test(NAME embedded_art COMMAND embedded_art_test)

add_executable(http_test tests/http_test.cpp src/net/http.cpp src/net/tls.cpp src/platform/platform.cpp)
target_include_directories(http_test PRIVATE src)
target_link_libraries(http_test PRIVATE Threads::Threads)
add_test(NAME http COMMAND http_test)

add_executable(online_cover_test tests/online_cover_test.cpp src/art/online_cover.cpp src/platform/platform.cpp)
target_include_directories(online_cover_test PRIVATE src)
add_test(NAME online_cover COMMAND online_cover_test)

add_executable(mixer_test tests/mixer_test.cpp)
target_include_directories(mixer_test PRIVATE src)
add_test(NAME mixer COMMAND mixer_test)

add_executable(trigger_gesture_test tests/trigger_gesture_test.cpp)
target_include_directories(trigger_gesture_test PRIVATE src)
add_test(NAME trigger_gesture COMMAND trigger_gesture_test)

add_executable(bc7_test tests/bc7_test.cpp src/art/bc7.cpp src/art/cover_art.cpp src/platform/platform.cpp)
target_include_directories(bc7_test PRIVATE src)
add_test(NAME bc7 COMMAND bc7_test ${CMAKE_SOURCE_DIR}/tests/assets/cover_src.jpg)

add_executable(sig_scan_test tests/sig_scan_test.cpp src/game/sig_scan.cpp)
target_include_directories(sig_scan_test PRIVATE src)
add_test(NAME sig_scan COMMAND sig_scan_test)

# Host RE tool: sigscan EBOOT find|xref|resolve (not part of the payload)
add_executable(sigscan tools/sigscan/sigscan.cpp src/game/sig_scan.cpp)
target_include_directories(sigscan PRIVATE src)

add_executable(music_test tests/music_test.cpp src/source/audio_decoder.cpp src/source/decoders_impl.c
  src/source/music_library.cpp src/source/file_player.cpp src/source/station_switch.cpp src/source/embedded_art.cpp
  src/audio/pcm_pipeline.cpp src/art/cover_art.cpp src/art/no_artwork.cpp src/platform/platform.cpp)
target_include_directories(music_test PRIVATE src)
target_link_libraries(music_test PRIVATE Threads::Threads)
add_test(NAME music COMMAND music_test ${CMAKE_SOURCE_DIR}/tests/assets/music)

add_executable(cover_test tests/cover_test.cpp src/art/cover_art.cpp src/platform/platform.cpp)
target_include_directories(cover_test PRIVATE src)
target_link_libraries(cover_test PRIVATE Threads::Threads)
add_test(NAME cover COMMAND cover_test ${CMAKE_SOURCE_DIR}/tests/assets/cover_src.jpg
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

# (slx and its fake libpulse tests live in the slx-ps5 submodule: port/slx, `make test` there)
endif()

# Warnings for our own code: every target of this directory (mbedTLS builds in its own directory,
# untouched). The vendored public-domain decoders (src/third_party) are compiled quietly.
get_property(_sr_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(_t IN LISTS _sr_targets)
  target_compile_options(${_t} PRIVATE -Wall -Wextra)
  # vendored nlohmann/json 3.11.2 trips this one in newer clang (the PS5 SDK's)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(${_t} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wno-deprecated-literal-operator>)
  endif()
endforeach()
set_source_files_properties(src/source/decoders_impl.c PROPERTIES COMPILE_OPTIONS "-w")
