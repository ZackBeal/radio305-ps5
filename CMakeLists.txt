cmake_minimum_required(VERSION 3.20)
project(spotify_radio CXX C)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Host build:  cmake -B build-host && cmake --build build-host
# PS5 build:   ${PS5_PAYLOAD_SDK}/bin/prospero-cmake -B build-ps5 && cmake --build build-ps5
#              (SDK v0.50; the toolchain sets PS5=TRUE, which turns on SR_PS5)
option(SR_WITH_CSPOT "Build the real Spotify source (needs third_party/cspot)" OFF)
option(SR_WITH_TLS "HTTPS for album art of local songs (needs third_party/mbedtls: scripts/fetch-mbedtls.sh)" ON)
option(SR_PS5 "Target PS5" ${PS5})

add_executable(spotify-radio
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
  src/art/cover_worker.cpp
  src/art/bc7.cpp
  src/art/no_artwork.cpp
  src/art/online_cover.cpp
  src/audio/pcm_pipeline.cpp
  src/sink/sinks.cpp
  src/platform/platform.cpp
  src/game/ps5_game_memory.cpp
  src/sink/vipatch_sink.cpp
  src/sink/vipatch_control.cpp
  src/sink/native_sink.cpp
  src/game/ps5_game_kernel.cpp
  src/game/block_mapper.cpp
  src/game/sig_values.cpp
  src/game/no_track.cpp
  src/game/text_store.cpp
  src/game/station_takeover.cpp
  src/game/wheel_refresh.cpp
  src/game/station_icon.cpp
)
target_include_directories(spotify-radio PRIVATE src)
find_package(Threads REQUIRED)
target_link_libraries(spotify-radio PRIVATE Threads::Threads)

if(SR_PS5)
  # Read-only check of the GTA VI signature table against the running game (docs/native-radio-plan.md)
  add_executable(radio-probe tools/radio-probe/probe.cpp src/game/ps5_game_memory.cpp src/game/no_track.cpp src/art/bc7.cpp src/platform/platform.cpp)
  target_include_directories(radio-probe PRIVATE src)
  target_compile_definitions(radio-probe PRIVATE SR_PS5=1)
  set_target_properties(radio-probe PROPERTIES SUFFIX ".elf")
  target_link_libraries(radio-probe PRIVATE kernel)

  target_compile_definitions(spotify-radio PRIVATE SR_PS5=1)
  set_target_properties(spotify-radio PROPERTIES SUFFIX ".elf")
  # libkernel provides sceKernelSendNotificationRequest
  target_link_libraries(spotify-radio PRIVATE kernel)
endif()

if(SR_WITH_TLS OR SR_WITH_CSPOT)
  # mbedTLS 3.6.8 LTS (pinned: scripts/fetch-mbedtls.sh checks the release tarball's SHA-256),
  # static, no programs/tests. bell's FindMbedTLS uses find_path/find_library, which honour
  # preset cache entries, so point them at our targets instead of a system 4.x.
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
  set(MBEDTLS_INCLUDE_DIRS ${CMAKE_SOURCE_DIR}/third_party/mbedtls/include CACHE PATH "" FORCE)
  set(MBEDTLS_LIBRARY mbedtls CACHE STRING "" FORCE)
  set(MBEDX509_LIBRARY mbedx509 CACHE STRING "" FORCE)
  set(MBEDCRYPTO_LIBRARY mbedcrypto CACHE STRING "" FORCE)
endif()
if(SR_WITH_TLS)
  target_compile_definitions(spotify-radio PRIVATE SR_WITH_TLS=1)
  target_link_libraries(spotify-radio PRIVATE mbedtls mbedx509 mbedcrypto)
endif()

if(SR_WITH_CSPOT)
  # Pinned: cspot develop 0a928b5, bell e7325dd.
  # third_party/cspot is a symlink to a local checkout.
  set(CMAKE_CXX_STANDARD 20)
  set(CMAKE_POLICY_VERSION_MINIMUM 3.5)  # cspot/bell/nlohmann still say cmake_minimum_required(2.8)

  # bell: only what cspot needs (tremor Vorbis is always built; HTTP server + mDNS for Zeroconf).
  set(BELL_DISABLE_CODECS ON CACHE BOOL "" FORCE)
  set(BELL_DISABLE_SINKS ON CACHE BOOL "" FORCE)
  set(BELL_DISABLE_MQTT ON CACHE BOOL "" FORCE)
  set(BELL_DISABLE_AVAHI ON CACHE BOOL "" FORCE)  # PS5 has no avahi; use the same built-in mDNS on host
  # bell's nanopb 0.4.6-dev generator calls protobuf.reflection.MakeClass, removed in Python
  # protobuf 5+. Generate from a patched copy in the build tree (FindNanopb copies it anyway).
  set(_npb_src ${CMAKE_SOURCE_DIR}/third_party/cspot/cspot/bell/external/nanopb/generator)
  set(_npb_dst ${CMAKE_BINARY_DIR}/nanopb-generator-compat)
  file(COPY ${_npb_src}/ DESTINATION ${_npb_dst})
  file(READ ${_npb_dst}/nanopb_generator.py _npb_py)
  string(REPLACE "msg = reflection.MakeClass(desc)()"
    "msg = (getattr(reflection, 'MakeClass', None) or __import__('google.protobuf.message_factory', fromlist=['x']).GetMessageClass)(desc)()"
    _npb_py "${_npb_py}")
  file(WRITE ${_npb_dst}/nanopb_generator.py "${_npb_py}")
  set(NANOPB_GENERATOR_SOURCE_DIR ${_npb_dst} CACHE PATH "" FORCE)
  add_subdirectory(third_party/cspot/cspot cspot EXCLUDE_FROM_ALL)
  # bell sources miss a few standard includes that current compilers no longer pull in
  # transitively; force them rather than editing the pinned checkout.
  target_compile_options(bell PUBLIC "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include cstdint>"
    "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include cstring>" "$<$<COMPILE_LANGUAGE:CXX>:SHELL:-include stdexcept>")
  target_sources(spotify-radio PRIVATE src/spotify/spotify_session.cpp)
  target_compile_definitions(spotify-radio PRIVATE SR_WITH_CSPOT=1)
  target_link_libraries(spotify-radio PRIVATE cspot)
endif()

if(NOT SR_PS5)
enable_testing()
add_executable(pipeline_test tests/pipeline_test.cpp src/audio/pcm_pipeline.cpp)
target_include_directories(pipeline_test PRIVATE src)
target_link_libraries(pipeline_test PRIVATE Threads::Threads)
add_test(NAME pipeline COMMAND pipeline_test)

add_executable(vipatch_sink_test tests/vipatch_sink_test.cpp src/audio/pcm_pipeline.cpp
  src/sink/vipatch_sink.cpp src/sink/vipatch_control.cpp src/platform/platform.cpp
  src/art/cover_art.cpp src/art/cover_worker.cpp)
target_include_directories(vipatch_sink_test PRIVATE src)
target_link_libraries(vipatch_sink_test PRIVATE Threads::Threads)
add_test(NAME vipatch_sink COMMAND vipatch_sink_test)

add_executable(native_sink_test tests/native_sink_test.cpp src/sink/native_sink.cpp src/game/sig_values.cpp src/game/block_mapper.cpp
  src/game/station_takeover.cpp src/game/no_track.cpp src/game/text_store.cpp src/game/wheel_refresh.cpp
  src/game/station_icon.cpp src/art/bc7.cpp src/art/cover_art.cpp src/art/no_artwork.cpp
  src/audio/pcm_pipeline.cpp src/platform/platform.cpp)
target_include_directories(native_sink_test PRIVATE src)
target_link_libraries(native_sink_test PRIVATE Threads::Threads)
add_test(NAME native_sink COMMAND native_sink_test)

add_executable(no_track_test tests/no_track_test.cpp src/game/no_track.cpp)
target_include_directories(no_track_test PRIVATE src)
add_test(NAME no_track COMMAND no_track_test)

add_executable(station_takeover_test tests/station_takeover_test.cpp src/game/station_takeover.cpp src/game/no_track.cpp
  src/game/text_store.cpp src/platform/platform.cpp)
target_include_directories(station_takeover_test PRIVATE src)
add_test(NAME station_takeover COMMAND station_takeover_test)

add_executable(wheel_refresh_test tests/wheel_refresh_test.cpp src/game/wheel_refresh.cpp src/platform/platform.cpp)
target_include_directories(wheel_refresh_test PRIVATE src)
add_test(NAME wheel_refresh COMMAND wheel_refresh_test)

add_executable(station_icon_test tests/station_icon_test.cpp src/game/station_icon.cpp src/platform/platform.cpp)
target_include_directories(station_icon_test PRIVATE src)
add_test(NAME station_icon COMMAND station_icon_test)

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
  src/audio/pcm_pipeline.cpp src/art/cover_art.cpp src/platform/platform.cpp src/sink/vipatch_sink.cpp)
target_include_directories(music_test PRIVATE src)
target_link_libraries(music_test PRIVATE Threads::Threads)
add_test(NAME music COMMAND music_test ${CMAKE_SOURCE_DIR}/tests/assets/music)

add_executable(cover_test tests/cover_test.cpp src/art/cover_art.cpp src/art/cover_worker.cpp
  src/platform/platform.cpp)
target_include_directories(cover_test PRIVATE src)
target_link_libraries(cover_test PRIVATE Threads::Threads)
add_test(NAME cover COMMAND cover_test ${CMAKE_SOURCE_DIR}/tests/assets/cover_src.jpg
  WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
endif()
