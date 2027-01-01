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

# The signature tables of the game versions this build supports, compiled in (src/game/sigs/;
# a gta6-sigs.txt on the console still overrides them). Each entry: file|name|title_id|audited.
# Only addresses and live checks, no game code.
set(SR_BUILTIN_SIGS_ENTRIES
  "PPSA38500-01.002.001.txt|PPSA38500 01.002.001|PPSA38500|ON"
  "PPSA01547-01.003.001.txt|PPSA01547 01.003.001|PPSA01547|ON"
  "PPSA38500-01.003.001.txt|PPSA38500 01.003.001|PPSA38500|ON"
)
set(SR_BUILTIN_SIGS_TABLE_INIT "")
set(SR_BUILTIN_SIGS_FILES "")
foreach(_entry IN LISTS SR_BUILTIN_SIGS_ENTRIES)
  string(REPLACE "|" ";" _parts "${_entry}")
  list(GET _parts 0 _file)
  list(GET _parts 1 _name)
  list(GET _parts 2 _title)
  list(GET _parts 3 _audited)
  file(READ ${CMAKE_SOURCE_DIR}/src/game/sigs/${_file} _text)
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS src/game/sigs/${_file})
  if(_audited)
    set(_audited_cpp "true")
  else()
    set(_audited_cpp "false")
  endif()
  if(SR_BUILTIN_SIGS_FILES STREQUAL "")
    set(SR_BUILTIN_SIGS_FILES "${_file}")
  else()
    set(SR_BUILTIN_SIGS_FILES "${SR_BUILTIN_SIGS_FILES}, ${_file}")
  endif()
  string(APPEND SR_BUILTIN_SIGS_TABLE_INIT
    "    {\"${_name}\", \"${_title}\",\n     R\"SRSIGS(${_text})SRSIGS\", ${_audited_cpp}},\n")
endforeach()
configure_file(src/game/sigs/builtin_sigs.cpp.in ${CMAKE_BINARY_DIR}/generated/builtin_sigs.cpp @ONLY)
set(SR_BUILTIN_SIGS_SRC ${CMAKE_BINARY_DIR}/generated/builtin_sigs.cpp)

# Apple ALAC reference decoder (vendored in src/third_party/alac): built quietly (-w) below,
# so third-party warnings stay out while our own code keeps -Wall -Wextra.
add_library(alac_ref STATIC
  src/third_party/alac/ALACBitUtilities.c
  src/third_party/alac/ALACDecoder.cpp
  src/third_party/alac/ag_dec.c
  src/third_party/alac/dp_dec.c
  src/third_party/alac/matrix_dec.c
  src/third_party/alac/EndianPortable.c)
target_include_directories(alac_ref SYSTEM PUBLIC src/third_party/alac)
target_compile_options(alac_ref PRIVATE -w)

add_executable(radio305-core
  ${SR_BUILTIN_SIGS_SRC}
  src/main.cpp
  src/config.cpp
  src/heartbeat.cpp
  src/health_snapshot.cpp
  src/shutdown_deadline.cpp
  src/source/test_sources.cpp
  src/source/net_source.cpp
  src/source/soloist_link.cpp
  src/net/http.cpp
  src/net/tls.cpp
  src/source/audio_decoder.cpp
  src/source/decoders_impl.c
  src/source/music_library.cpp
  src/source/file_player.cpp
  src/source/dlna_source.cpp
  src/source/station_switch.cpp
  src/source/embedded_art.cpp
  src/dlna/avtransport.cpp
  src/dlna/descriptors.cpp
  src/dlna/didl.cpp
  src/dlna/http.cpp
  src/dlna/media_fetcher.cpp
  src/dlna/renderer.cpp
  src/dlna/soap.cpp
  src/dlna/ssdp.cpp
  src/airplay/rtsp.cpp
  src/airplay/rtp.cpp
  src/airplay/sdp.cpp
  src/airplay/dmap.cpp
  src/airplay/jitter.cpp
  src/airplay/alac.cpp
  src/mdns/mdns.cpp
  src/mdns/mdns_responder.cpp
  src/art/cover_art.cpp
  src/art/bc7.cpp
  src/art/no_artwork.cpp
  src/art/online_cover.cpp
  src/audio/pcm_pipeline.cpp
  src/audio/streaming_mp3.cpp
  src/audio/streaming_audio.cpp
  src/sink/sinks.cpp
  src/platform/platform.cpp
  src/platform/atomic_file.cpp
  src/platform/redact.cpp
  src/game/ps5_game_memory.cpp
  src/sink/native_sink.cpp
  src/game/ps5_game_kernel.cpp
  src/game/block_mapper.cpp
  src/game/sig_values.cpp
  src/game/no_track.cpp
  src/game/evict_hook.cpp
  src/game/text_store.cpp
  src/game/track_info.cpp
  src/game/song_line.cpp
  src/game/station_takeover.cpp
  src/game/wheel_refresh.cpp
  src/game/station_icon.cpp
  src/game/settings_menu.cpp
  src/game/radio_hint.cpp
)
target_include_directories(radio305-core PRIVATE src)
target_compile_definitions(radio305-core PRIVATE SR_VERSION="${SR_VERSION}")
find_package(Threads REQUIRED)
target_link_libraries(radio305-core PRIVATE Threads::Threads alac_ref)

if(SR_PS5)
  # Read-only check of the GTA VI signature table against the running game (docs/history/native-radio-plan.md)
  add_executable(radio-probe tools/radio-probe/probe.cpp src/game/ps5_game_memory.cpp src/game/no_track.cpp
    src/game/evict_hook.cpp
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
  target_sources(radio305-core PRIVATE
    src/airplay/raop_crypto.cpp
    src/airplay/raop_session.cpp
    src/airplay/dacp.cpp
    src/source/airplay_source.cpp)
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
  src/art/cover_art.cpp src/platform/platform.cpp src/platform/atomic_file.cpp src/platform/redact.cpp
  src/health_snapshot.cpp)
target_include_directories(net_source_test PRIVATE src)
target_link_libraries(net_source_test PRIVATE Threads::Threads)
add_test(NAME net_source COMMAND net_source_test)
set_tests_properties(net_source PROPERTIES TIMEOUT 30)

set(SR_NATIVE_SINK_SOURCES src/config.cpp src/sink/native_sink.cpp src/game/sig_values.cpp ${SR_BUILTIN_SIGS_SRC} src/game/block_mapper.cpp
  src/game/station_takeover.cpp src/game/no_track.cpp src/game/evict_hook.cpp src/game/text_store.cpp src/game/wheel_refresh.cpp
  src/game/track_info.cpp src/game/song_line.cpp
  src/game/station_icon.cpp src/game/settings_menu.cpp src/game/radio_hint.cpp src/art/bc7.cpp src/art/cover_art.cpp src/art/no_artwork.cpp
  src/audio/pcm_pipeline.cpp src/platform/platform.cpp src/platform/atomic_file.cpp src/platform/redact.cpp
  src/health_snapshot.cpp)
set(SR_NATIVE_SINK_TEST_SOURCES tests/native_sink_test.cpp ${SR_NATIVE_SINK_SOURCES})
add_executable(native_sink_test ${SR_NATIVE_SINK_TEST_SOURCES})
target_include_directories(native_sink_test PRIVATE src)
target_link_libraries(native_sink_test PRIVATE Threads::Threads)
add_test(NAME native_sink COMMAND native_sink_test)

add_executable(multi_version_test tests/multi_version_test.cpp ${SR_NATIVE_SINK_SOURCES})
target_include_directories(multi_version_test PRIVATE src)
target_link_libraries(multi_version_test PRIVATE Threads::Threads)
add_test(NAME multi_version COMMAND multi_version_test)

add_executable(native_sink_moved_test ${SR_NATIVE_SINK_TEST_SOURCES})
target_include_directories(native_sink_moved_test PRIVATE src)
target_link_libraries(native_sink_moved_test PRIVATE Threads::Threads)
target_compile_definitions(native_sink_moved_test PRIVATE TEST_IMAGE_BASE=0x6234000)
add_test(NAME native_sink_moved COMMAND native_sink_moved_test)

add_executable(heartbeat_test tests/heartbeat_test.cpp src/heartbeat.cpp src/platform/platform.cpp
  src/platform/atomic_file.cpp)
target_include_directories(heartbeat_test PRIVATE src)
target_link_libraries(heartbeat_test PRIVATE Threads::Threads)
add_test(NAME heartbeat COMMAND heartbeat_test)

add_executable(health_snapshot_test tests/health_snapshot_test.cpp src/health_snapshot.cpp
  src/platform/redact.cpp src/platform/platform.cpp src/platform/atomic_file.cpp)
target_include_directories(health_snapshot_test PRIVATE src)
target_compile_definitions(health_snapshot_test PRIVATE SR_VERSION="${SR_VERSION}")
target_link_libraries(health_snapshot_test PRIVATE Threads::Threads)
add_test(NAME health_snapshot COMMAND health_snapshot_test)

add_executable(shutdown_deadline_test tests/shutdown_deadline_test.cpp src/shutdown_deadline.cpp
  src/platform/atomic_file.cpp)
target_include_directories(shutdown_deadline_test PRIVATE src)
target_link_libraries(shutdown_deadline_test PRIVATE Threads::Threads)
add_test(NAME shutdown_deadline COMMAND shutdown_deadline_test)

add_executable(atomic_file_test tests/atomic_file_test.cpp src/platform/atomic_file.cpp)
target_include_directories(atomic_file_test PRIVATE src)
target_link_libraries(atomic_file_test PRIVATE Threads::Threads)
add_test(NAME atomic_file COMMAND atomic_file_test)

add_executable(proc_supervise_test tests/proc_supervise_test.c)
target_include_directories(proc_supervise_test PRIVATE tools/sr-launch)
add_test(NAME proc_supervise COMMAND proc_supervise_test)

add_executable(sr_launch_atomic_test tests/sr_launch_atomic_test.c tools/sr-launch/atomic_write.c)
target_include_directories(sr_launch_atomic_test PRIVATE tools/sr-launch)
add_test(NAME sr_launch_atomic COMMAND sr_launch_atomic_test)

add_executable(sr_launch_hang_test tests/sr_launch_hang_test.c)
target_include_directories(sr_launch_hang_test PRIVATE tools/sr-launch)
add_test(NAME sr_launch_hang COMMAND sr_launch_hang_test)

add_executable(no_track_test tests/no_track_test.cpp src/game/no_track.cpp src/game/evict_hook.cpp)
target_include_directories(no_track_test PRIVATE src)
add_test(NAME no_track COMMAND no_track_test)

add_executable(settings_menu_test tests/settings_menu_test.cpp src/game/settings_menu.cpp src/platform/platform.cpp)
target_include_directories(settings_menu_test PRIVATE src)
add_test(NAME settings_menu COMMAND settings_menu_test)

add_executable(station_takeover_test tests/station_takeover_test.cpp src/game/station_takeover.cpp src/game/no_track.cpp
  src/game/evict_hook.cpp src/game/text_store.cpp src/game/track_info.cpp src/game/song_line.cpp src/platform/platform.cpp)
target_include_directories(station_takeover_test PRIVATE src)
add_test(NAME station_takeover COMMAND station_takeover_test)

add_executable(evict_hook_test tests/evict_hook_test.cpp src/game/evict_hook.cpp src/platform/platform.cpp)
target_include_directories(evict_hook_test PRIVATE src)
add_test(NAME evict_hook COMMAND evict_hook_test)

add_executable(song_line_test tests/song_line_test.cpp src/game/song_line.cpp src/game/track_info.cpp
  src/game/station_takeover.cpp src/game/no_track.cpp src/game/evict_hook.cpp src/game/text_store.cpp src/platform/platform.cpp)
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

add_executable(radio_hint_test tests/radio_hint_test.cpp src/game/radio_hint.cpp)
target_include_directories(radio_hint_test PRIVATE src)
add_test(NAME radio_hint COMMAND radio_hint_test)

add_executable(config_test tests/config_test.cpp src/config.cpp src/platform/platform.cpp
  src/platform/atomic_file.cpp src/game/radio_hint.cpp)
target_include_directories(config_test PRIVATE src)
add_test(NAME config COMMAND config_test)

add_executable(log_test tests/log_test.cpp src/platform/platform.cpp)
target_include_directories(log_test PRIVATE src)
target_link_libraries(log_test PRIVATE Threads::Threads)
add_test(NAME log COMMAND log_test)

add_executable(redact_test tests/redact_test.cpp src/platform/redact.cpp)
target_include_directories(redact_test PRIVATE src)
add_test(NAME redact COMMAND redact_test)

# SoloistLink hardening: slx.id, hang file, escalation, redacted log lines (L5-2/L5-4/L5-15/L5-11)
add_executable(soloist_link_test tests/soloist_link_test.cpp src/source/soloist_link.cpp
  src/net/http.cpp src/net/tls.cpp src/art/cover_art.cpp src/audio/pcm_pipeline.cpp
  src/platform/platform.cpp src/platform/atomic_file.cpp src/platform/redact.cpp src/health_snapshot.cpp)
target_include_directories(soloist_link_test PRIVATE src)
target_link_libraries(soloist_link_test PRIVATE Threads::Threads)
add_test(NAME soloist_link COMMAND soloist_link_test)

add_executable(bc7_test tests/bc7_test.cpp src/art/bc7.cpp src/art/cover_art.cpp src/platform/platform.cpp)
target_include_directories(bc7_test PRIVATE src)
add_test(NAME bc7 COMMAND bc7_test ${CMAKE_SOURCE_DIR}/tests/assets/cover_src.jpg)

add_executable(sig_scan_test tests/sig_scan_test.cpp src/game/sig_scan.cpp)
target_include_directories(sig_scan_test PRIVATE src)
add_test(NAME sig_scan COMMAND sig_scan_test)

add_executable(kill_payloads_test tests/kill_payloads_test.c)
add_test(NAME kill_payloads COMMAND kill_payloads_test)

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

# DLNA PoC (host-only, exploratory: docs/explore/next-sources.md)
add_executable(dlna_ssdp_test tests/dlna_ssdp_test.cpp src/dlna/ssdp.cpp)
target_include_directories(dlna_ssdp_test PRIVATE src)
add_test(NAME dlna_ssdp COMMAND dlna_ssdp_test)

add_executable(dlna_descriptors_test tests/dlna_descriptors_test.cpp src/dlna/descriptors.cpp)
target_include_directories(dlna_descriptors_test PRIVATE src)
add_test(NAME dlna_descriptors COMMAND dlna_descriptors_test)

add_executable(dlna_soap_test tests/dlna_soap_test.cpp src/dlna/soap.cpp)
target_include_directories(dlna_soap_test PRIVATE src)
add_test(NAME dlna_soap COMMAND dlna_soap_test)

add_executable(dlna_http_test tests/dlna_http_test.cpp src/dlna/http.cpp)
target_include_directories(dlna_http_test PRIVATE src)
add_test(NAME dlna_http COMMAND dlna_http_test)

add_executable(dlna_avtransport_test tests/dlna_avtransport_test.cpp src/dlna/avtransport.cpp src/dlna/soap.cpp)
target_include_directories(dlna_avtransport_test PRIVATE src)
add_test(NAME dlna_avtransport COMMAND dlna_avtransport_test)

add_executable(dlna_renderer_test tests/dlna_renderer_test.cpp
  src/dlna/renderer.cpp src/dlna/avtransport.cpp src/dlna/soap.cpp
  src/dlna/http.cpp src/dlna/descriptors.cpp)
target_include_directories(dlna_renderer_test PRIVATE src)
add_test(NAME dlna_renderer COMMAND dlna_renderer_test)

add_executable(streaming_mp3_test tests/streaming_mp3_test.cpp
  src/audio/streaming_mp3.cpp src/source/decoders_impl.c)
target_include_directories(streaming_mp3_test PRIVATE src)
add_test(NAME streaming_mp3 COMMAND streaming_mp3_test ${CMAKE_SOURCE_DIR}/tests/assets/music)

add_executable(dlna_media_fetcher_test tests/dlna_media_fetcher_test.cpp src/dlna/media_fetcher.cpp)
target_include_directories(dlna_media_fetcher_test PRIVATE src)
target_link_libraries(dlna_media_fetcher_test PRIVATE Threads::Threads)
add_test(NAME dlna_media_fetcher COMMAND dlna_media_fetcher_test)

add_executable(dlna_didl_test tests/dlna_didl_test.cpp src/dlna/didl.cpp)
target_include_directories(dlna_didl_test PRIVATE src)
add_test(NAME dlna_didl COMMAND dlna_didl_test)

add_executable(streaming_audio_test tests/streaming_audio_test.cpp
  src/audio/streaming_audio.cpp src/audio/streaming_mp3.cpp src/source/decoders_impl.c)
target_include_directories(streaming_audio_test PRIVATE src)
add_test(NAME streaming_audio COMMAND streaming_audio_test ${CMAKE_SOURCE_DIR}/tests/assets/music)

add_executable(dlna_source_test tests/dlna_source_test.cpp
  src/source/dlna_source.cpp
  src/dlna/renderer.cpp src/dlna/avtransport.cpp src/dlna/soap.cpp
  src/dlna/http.cpp src/dlna/descriptors.cpp src/dlna/ssdp.cpp
  src/dlna/didl.cpp src/dlna/media_fetcher.cpp
  src/audio/streaming_audio.cpp src/audio/streaming_mp3.cpp src/audio/pcm_pipeline.cpp
  src/source/decoders_impl.c
  src/art/cover_art.cpp src/platform/platform.cpp)
target_include_directories(dlna_source_test PRIVATE src)
target_link_libraries(dlna_source_test PRIVATE Threads::Threads)
add_test(NAME dlna_source COMMAND dlna_source_test)

add_executable(mdns_test tests/mdns_test.cpp src/mdns/mdns.cpp)
target_include_directories(mdns_test PRIVATE src)
add_test(NAME mdns COMMAND mdns_test)

add_executable(airplay_rtsp_test tests/airplay_rtsp_test.cpp src/airplay/rtsp.cpp)
target_include_directories(airplay_rtsp_test PRIVATE src)
add_test(NAME airplay_rtsp COMMAND airplay_rtsp_test)

add_executable(airplay_rtp_test tests/airplay_rtp_test.cpp src/airplay/rtp.cpp)
target_include_directories(airplay_rtp_test PRIVATE src)
add_test(NAME airplay_rtp COMMAND airplay_rtp_test)

add_executable(airplay_sdp_test tests/airplay_sdp_test.cpp src/airplay/sdp.cpp)
target_include_directories(airplay_sdp_test PRIVATE src)
add_test(NAME airplay_sdp COMMAND airplay_sdp_test)

add_executable(airplay_dmap_test tests/airplay_dmap_test.cpp src/airplay/dmap.cpp)
target_include_directories(airplay_dmap_test PRIVATE src)
add_test(NAME airplay_dmap COMMAND airplay_dmap_test)

add_executable(airplay_jitter_test tests/airplay_jitter_test.cpp src/airplay/jitter.cpp)
target_include_directories(airplay_jitter_test PRIVATE src)
add_test(NAME airplay_jitter COMMAND airplay_jitter_test)

add_executable(airplay_alac_test tests/airplay_alac_test.cpp src/airplay/alac.cpp)
target_include_directories(airplay_alac_test PRIVATE src)
target_link_libraries(airplay_alac_test PRIVATE alac_ref)
add_test(NAME airplay_alac COMMAND airplay_alac_test)

add_executable(mdns_responder_test tests/mdns_responder_test.cpp src/mdns/mdns.cpp src/mdns/mdns_responder.cpp
  src/platform/platform.cpp)
target_include_directories(mdns_responder_test PRIVATE src)
target_link_libraries(mdns_responder_test PRIVATE Threads::Threads)
add_test(NAME mdns_responder COMMAND mdns_responder_test)

add_executable(airplay_dacp_test tests/airplay_dacp_test.cpp src/airplay/dacp.cpp src/mdns/mdns.cpp
  src/platform/platform.cpp)
target_include_directories(airplay_dacp_test PRIVATE src)
target_link_libraries(airplay_dacp_test PRIVATE Threads::Threads)
add_test(NAME airplay_dacp COMMAND airplay_dacp_test)

if(SR_WITH_TLS)
add_executable(airplay_crypto_test tests/airplay_crypto_test.cpp src/airplay/raop_crypto.cpp)
target_include_directories(airplay_crypto_test PRIVATE src)
target_link_libraries(airplay_crypto_test PRIVATE mbedcrypto)
add_test(NAME airplay_crypto COMMAND airplay_crypto_test)

add_executable(airplay_session_test tests/airplay_session_test.cpp src/airplay/raop_session.cpp src/airplay/rtsp.cpp
  src/airplay/sdp.cpp src/airplay/dmap.cpp src/airplay/raop_crypto.cpp)
target_include_directories(airplay_session_test PRIVATE src)
target_link_libraries(airplay_session_test PRIVATE mbedcrypto)
add_test(NAME airplay_session COMMAND airplay_session_test)

add_executable(airplay_source_test tests/airplay_source_test.cpp
  src/source/airplay_source.cpp
  src/airplay/rtsp.cpp src/airplay/rtp.cpp src/airplay/sdp.cpp
  src/airplay/dmap.cpp src/airplay/jitter.cpp src/airplay/alac.cpp
  src/airplay/raop_crypto.cpp src/airplay/raop_session.cpp src/airplay/dacp.cpp
  src/mdns/mdns.cpp src/mdns/mdns_responder.cpp
  src/audio/pcm_pipeline.cpp
  src/art/cover_art.cpp src/platform/platform.cpp)
target_include_directories(airplay_source_test PRIVATE src)
target_link_libraries(airplay_source_test PRIVATE alac_ref mbedcrypto Threads::Threads)
add_test(NAME airplay_source COMMAND airplay_source_test)
endif()

# Host-only DLNA PoC runner (docs/explore/next-sources.md).
add_executable(dlna-poc tools/dlna-poc/main.cpp
  src/dlna/renderer.cpp src/dlna/avtransport.cpp src/dlna/soap.cpp
  src/dlna/http.cpp src/dlna/descriptors.cpp src/dlna/ssdp.cpp
  src/dlna/media_fetcher.cpp
  src/audio/streaming_mp3.cpp src/source/decoders_impl.c)
target_include_directories(dlna-poc PRIVATE src)
target_link_libraries(dlna-poc PRIVATE Threads::Threads)

# (slx and its fake libpulse tests live in the slx-ps5 submodule: port/slx, `make test` there)
endif()

# Warnings for our own code: every target of this directory (mbedTLS builds in its own directory,
# untouched). The vendored public-domain decoders (src/third_party) are compiled quietly.
get_property(_sr_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(_t IN LISTS _sr_targets)
  # alac_ref carries its own -w (third-party Apple code, see above)
  if(_t STREQUAL alac_ref)
    continue()
  endif()
  target_compile_options(${_t} PRIVATE -Wall -Wextra)
  # vendored nlohmann/json 3.11.2 trips this one in newer clang (the PS5 SDK's)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(${_t} PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wno-deprecated-literal-operator>)
  endif()
endforeach()
set_source_files_properties(src/source/decoders_impl.c PROPERTIES COMPILE_OPTIONS "-w")
