# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(lume_moonlight LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(LUME_MOONLIGHT_BUILD_TESTS "Build box/moonlight unit and loopback integration tests" ON)
option(LUME_MOONLIGHT_ENABLE_SANITIZERS "Enable ASan + UBSan on supported compilers" OFF)
set(LUME_MOONLIGHT_COMMON_C_DIR "" CACHE PATH
    "Pinned moonlight-common-c source with enet/ and nanors/ filled in (GPL-3.0-or-later); enables live streaming")
set(LUME_MOONLIGHT_OPUS_DIR "" CACHE PATH
    "Pinned libopus source (BSD-3-Clause); required together with LUME_MOONLIGHT_COMMON_C_DIR")

find_package(Threads REQUIRED)
# GameStream pairing and launch (RSA, AES-128-ECB, X.509, HTTPS with a client certificate).
find_package(OpenSSL 3.0 REQUIRED)

set(LUME_ML_MATH_LIB "")
if(NOT APPLE AND NOT WIN32)
    set(LUME_ML_MATH_LIB m)
endif()

set(LUME_ML_WARNINGS -Wall -Wextra -Werror -Wpedantic)
if(LUME_MOONLIGHT_ENABLE_SANITIZERS)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

get_filename_component(LUME_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)

# Standalone separate-process Moonlight / Sunshine adapter library (Contract 6).
# Core runtime build files (box/Cargo.toml, box/crates/*, box/audio/, rtc/, hub/)
# never link or reference moonlight-common-c.
add_library(lume_moonlight STATIC
    src/crypto.c
    src/pairing.c
    src/backend_limelight.c
    src/video_pipeline.c
    src/audio_pipeline.c
    src/input_control.c
    src/lifecycle.c
    src/adapter.c
    src/selftest.c
    # --- [A] GameStream client: pairing, serverinfo, applist, launch ---
    src/gamestream.c
    src/gs_identity.c
    src/gs_xml.c
    src/gs_http.c
    src/cli_pair.c
    # --- [B] live runtime: hub bus, LAF1 audio, Opus, --run ---
    src/runtime.c
    src/hub_bus.c
    src/laf1_egress.c
    src/opus_decode.c
    # --- end ---
    ${LUME_REPO_ROOT}/rtc/src/local_media_transport.c
    ${LUME_REPO_ROOT}/rtc/src/annexb.c
    ${LUME_REPO_ROOT}/rtc/src/tile_qos.c
    ${LUME_REPO_ROOT}/rtc/src/tile_fence.c
    ${LUME_REPO_ROOT}/rtc/src/au_wire.c
    ${LUME_REPO_ROOT}/box/audio/src/ring_buffer.c
    ${LUME_REPO_ROOT}/box/audio/src/audio_bus.c
    ${LUME_REPO_ROOT}/box/audio/src/audio_route_json.c
)

target_include_directories(lume_moonlight
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${LUME_REPO_ROOT}/rtc/include>
        $<BUILD_INTERFACE:${LUME_REPO_ROOT}/box/audio/include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${LUME_REPO_ROOT}/rtc/src
        ${LUME_REPO_ROOT}/box/audio/src
)
target_link_libraries(lume_moonlight PUBLIC Threads::Threads OpenSSL::SSL OpenSSL::Crypto ${LUME_ML_MATH_LIB})
target_compile_options(lume_moonlight PRIVATE ${LUME_ML_WARNINGS})

# Live build: pinned upstream moonlight-common-c (streaming) and libopus (audio decode), confined
# strictly to this separate-process adapter binary. Both or neither.
if(LUME_MOONLIGHT_COMMON_C_DIR OR LUME_MOONLIGHT_OPUS_DIR)
    if(NOT LUME_MOONLIGHT_COMMON_C_DIR OR NOT LUME_MOONLIGHT_OPUS_DIR)
        message(FATAL_ERROR
            "the live build needs both -DLUME_MOONLIGHT_COMMON_C_DIR and -DLUME_MOONLIGHT_OPUS_DIR "
            "(bash box/moonlight/fetch_moonlight_common_c.sh --out DIR)")
    endif()
    if(NOT EXISTS "${LUME_MOONLIGHT_COMMON_C_DIR}/src/Limelight.h" OR
       NOT EXISTS "${LUME_MOONLIGHT_COMMON_C_DIR}/enet/CMakeLists.txt" OR
       NOT EXISTS "${LUME_MOONLIGHT_COMMON_C_DIR}/nanors/rs.c")
        message(FATAL_ERROR
            "LUME_MOONLIGHT_COMMON_C_DIR='${LUME_MOONLIGHT_COMMON_C_DIR}' needs src/Limelight.h, enet/ and nanors/")
    endif()
    if(NOT EXISTS "${LUME_MOONLIGHT_OPUS_DIR}/include/opus_multistream.h")
        message(FATAL_ERROR "LUME_MOONLIGHT_OPUS_DIR='${LUME_MOONLIGHT_OPUS_DIR}' does not contain include/opus_multistream.h")
    endif()
    message(STATUS "lume-moonlight: live build with moonlight-common-c from ${LUME_MOONLIGHT_COMMON_C_DIR} and libopus from ${LUME_MOONLIGHT_OPUS_DIR}")

    set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build upstream libraries static inside the isolated adapter" FORCE)
    set(USE_MBEDTLS OFF CACHE BOOL "moonlight-common-c uses OpenSSL" FORCE)
    add_subdirectory("${LUME_MOONLIGHT_COMMON_C_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/moonlight-common-c" EXCLUDE_FROM_ALL)
    # Upstream is written for gnu11 (its default standalone build): strict -std=c11, inherited from
    # this project, hides getaddrinfo, strdup and sigaction in glibc headers.
    set_target_properties(moonlight-common-c enet PROPERTIES C_EXTENSIONS ON)

    set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
    set(OPUS_BUILD_TESTING OFF CACHE BOOL "" FORCE)
    set(OPUS_BUILD_PROGRAMS OFF CACHE BOOL "" FORCE)
    set(OPUS_INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
    set(OPUS_INSTALL_CMAKE_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
    # libopus writes CMAKE_BUILD_TYPE=Release into the cache when none is set (cmake/OpusBuildtype.cmake),
    # which would quietly turn this whole project, tests included, into an -O3 -DNDEBUG build.
    set(_lume_ml_build_type "${CMAKE_BUILD_TYPE}")
    add_subdirectory("${LUME_MOONLIGHT_OPUS_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/opus" EXCLUDE_FROM_ALL)
    if(NOT _lume_ml_build_type)
        set(CMAKE_BUILD_TYPE "" CACHE STRING "Choose the type of build." FORCE)
    endif()

    target_compile_definitions(lume_moonlight PUBLIC LUME_HAVE_MOONLIGHT_COMMON_C=1 LUME_HAVE_OPUS=1)
    target_link_libraries(lume_moonlight PUBLIC moonlight-common-c opus)
endif()

add_executable(lume-moonlight src/main.c)
target_include_directories(lume-moonlight PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(lume-moonlight PRIVATE lume_moonlight)
target_compile_options(lume-moonlight PRIVATE ${LUME_ML_WARNINGS})

if(ANDROID)
    set_target_properties(lume_moonlight lume-moonlight PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_compile_options(lume-moonlight PRIVATE -fPIE)
    target_link_options(lume-moonlight PRIVATE -pie)
endif()

if(LUME_MOONLIGHT_BUILD_TESTS AND NOT ANDROID)
    enable_testing()

    add_executable(test_ml_pairing_crypto tests/test_pairing_crypto.c)
    target_include_directories(test_ml_pairing_crypto PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_ml_pairing_crypto PRIVATE lume_moonlight)
    target_compile_options(test_ml_pairing_crypto PRIVATE ${LUME_ML_WARNINGS})
    add_test(NAME moonlight_pairing_crypto COMMAND test_ml_pairing_crypto)
    set_tests_properties(moonlight_pairing_crypto PROPERTIES TIMEOUT 30)

    # Video loopback links real rtc/ au_receiver.c alongside lume_moonlight (which already
    # includes real rtc/ local_media_transport.c, annexb.c, tile_qos.c, au_wire.c).
    add_executable(test_ml_video_loopback
        tests/test_video_loopback.c
        ${LUME_REPO_ROOT}/rtc/src/au_receiver.c
    )
    target_include_directories(test_ml_video_loopback PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${LUME_REPO_ROOT}/rtc/include
        ${LUME_REPO_ROOT}/rtc/src
    )
    target_link_libraries(test_ml_video_loopback PRIVATE lume_moonlight Threads::Threads)
    target_compile_options(test_ml_video_loopback PRIVATE ${LUME_ML_WARNINGS})
    add_test(NAME moonlight_video_loopback COMMAND test_ml_video_loopback)
    set_tests_properties(moonlight_video_loopback PROPERTIES TIMEOUT 60)

    add_executable(test_ml_audio_loopback tests/test_audio_loopback.c)
    target_include_directories(test_ml_audio_loopback PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_ml_audio_loopback PRIVATE lume_moonlight Threads::Threads ${LUME_ML_MATH_LIB})
    target_compile_options(test_ml_audio_loopback PRIVATE ${LUME_ML_WARNINGS})
    add_test(NAME moonlight_audio_loopback COMMAND test_ml_audio_loopback)
    set_tests_properties(moonlight_audio_loopback PROPERTIES TIMEOUT 30)

    add_executable(test_ml_input_evict_fence tests/test_input_evict_fence.c)
    target_include_directories(test_ml_input_evict_fence PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_ml_input_evict_fence PRIVATE lume_moonlight)
    target_compile_options(test_ml_input_evict_fence PRIVATE ${LUME_ML_WARNINGS})
    add_test(NAME moonlight_input_evict_fence COMMAND test_ml_input_evict_fence)
    set_tests_properties(moonlight_input_evict_fence PROPERTIES TIMEOUT 30)

    add_executable(test_ml_lifecycle_manifest tests/test_lifecycle_manifest.c)
    target_include_directories(test_ml_lifecycle_manifest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_ml_lifecycle_manifest PRIVATE lume_moonlight)
    target_compile_options(test_ml_lifecycle_manifest PRIVATE ${LUME_ML_WARNINGS})
    add_test(NAME moonlight_lifecycle_manifest
             COMMAND test_ml_lifecycle_manifest
             WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}")
    set_tests_properties(moonlight_lifecycle_manifest PROPERTIES TIMEOUT 30)

    # Runs the real binary: only a live build may print auth_strength "cryptographic".
    add_executable(test_ml_cli_modes tests/test_cli_modes.c)
    target_link_libraries(test_ml_cli_modes PRIVATE lume_moonlight)
    target_compile_options(test_ml_cli_modes PRIVATE ${LUME_ML_WARNINGS})
    add_test(NAME moonlight_cli_modes
             COMMAND test_ml_cli_modes $<TARGET_FILE:lume-moonlight>
                     "${CMAKE_CURRENT_SOURCE_DIR}/adapter-manifest.json")
    set_tests_properties(moonlight_cli_modes PROPERTIES TIMEOUT 90)

    # --- [A] GameStream client against a local host stand-in (real pairing crypto, loopback only) ---
    add_executable(test_ml_gamestream tests/test_gamestream.c tests/gs_host_stub.c)
    target_include_directories(test_ml_gamestream PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_link_libraries(test_ml_gamestream PRIVATE lume_moonlight)
    target_compile_options(test_ml_gamestream PRIVATE ${LUME_ML_WARNINGS})
    add_test(NAME moonlight_gamestream COMMAND test_ml_gamestream $<TARGET_FILE:lume-moonlight>)
    set_tests_properties(moonlight_gamestream PROPERTIES TIMEOUT 120)

    # --- [B] --run runtime against a fake hub, the host stand-in and the mock backend ---
    add_executable(test_ml_runtime_loopback tests/test_runtime_loopback.c tests/fake_hub.c
        ${LUME_REPO_ROOT}/rtc/src/au_receiver.c)
    target_include_directories(test_ml_runtime_loopback PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests
        ${LUME_REPO_ROOT}/rtc/include ${LUME_REPO_ROOT}/rtc/src)
    target_link_libraries(test_ml_runtime_loopback PRIVATE lume_moonlight Threads::Threads)
    target_compile_options(test_ml_runtime_loopback PRIVATE ${LUME_ML_WARNINGS})
    add_test(NAME moonlight_runtime_loopback COMMAND test_ml_runtime_loopback)
    set_tests_properties(moonlight_runtime_loopback PROPERTIES TIMEOUT 120)
    # --- end ---

    # The shipped binary end to end: --pair against the host stand-in, then --run with the fake hub.
    add_executable(test_ml_cli_end_to_end tests/test_cli_end_to_end.c tests/gs_host_stub.c tests/fake_hub.c)
    target_include_directories(test_ml_cli_end_to_end PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    target_link_libraries(test_ml_cli_end_to_end PRIVATE lume_moonlight Threads::Threads)
    target_compile_options(test_ml_cli_end_to_end PRIVATE ${LUME_ML_WARNINGS})
    add_test(NAME moonlight_cli_end_to_end COMMAND test_ml_cli_end_to_end $<TARGET_FILE:lume-moonlight>)
    set_tests_properties(moonlight_cli_end_to_end PROPERTIES TIMEOUT 120)
endif()
