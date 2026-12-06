# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(lume_moonlight LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(LUME_MOONLIGHT_BUILD_TESTS "Build box/moonlight unit and loopback integration tests" ON)
option(LUME_MOONLIGHT_ENABLE_SANITIZERS "Enable ASan + UBSan on supported compilers" OFF)
set(LUME_MOONLIGHT_COMMON_C_DIR "" CACHE PATH
    "Optional path to upstream moonlight-common-c checkout/build (GPL-3.0-or-later)")

find_package(Threads REQUIRED)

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
target_link_libraries(lume_moonlight PUBLIC Threads::Threads ${LUME_ML_MATH_LIB})
target_compile_options(lume_moonlight PRIVATE ${LUME_ML_WARNINGS})

# Optional upstream moonlight-common-c (Limelight.h) integration confined strictly
# to this separate-process adapter binary.
if(LUME_MOONLIGHT_COMMON_C_DIR)
    if(NOT EXISTS "${LUME_MOONLIGHT_COMMON_C_DIR}/src/Limelight.h")
        message(FATAL_ERROR
            "LUME_MOONLIGHT_COMMON_C_DIR='${LUME_MOONLIGHT_COMMON_C_DIR}' does not contain src/Limelight.h")
    endif()
    message(STATUS "lume-moonlight: linking pinned upstream moonlight-common-c from ${LUME_MOONLIGHT_COMMON_C_DIR}")
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build moonlight-common-c static inside isolated adapter" FORCE)
    add_subdirectory("${LUME_MOONLIGHT_COMMON_C_DIR}" "${CMAKE_CURRENT_BINARY_DIR}/moonlight-common-c" EXCLUDE_FROM_ALL)
    target_compile_definitions(lume_moonlight PRIVATE LUME_HAVE_MOONLIGHT_COMMON_C=1)
    target_include_directories(lume_moonlight PRIVATE "${LUME_MOONLIGHT_COMMON_C_DIR}/src")
    target_link_libraries(lume_moonlight PUBLIC moonlight-common-c)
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

    # Runs the real binary: in v0.6.0 it must say Moonlight is not enabled and a mock-only
    # build must not print auth_strength "cryptographic".
    add_executable(test_ml_cli_not_enabled tests/test_cli_not_enabled.c)
    target_link_libraries(test_ml_cli_not_enabled PRIVATE lume_moonlight)
    target_compile_options(test_ml_cli_not_enabled PRIVATE ${LUME_ML_WARNINGS})
    add_test(NAME moonlight_cli_not_enabled
             COMMAND test_ml_cli_not_enabled $<TARGET_FILE:lume-moonlight>
                     "${CMAKE_CURRENT_SOURCE_DIR}/adapter-manifest.json")
    set_tests_properties(moonlight_cli_not_enabled PROPERTIES TIMEOUT 90)
endif()
