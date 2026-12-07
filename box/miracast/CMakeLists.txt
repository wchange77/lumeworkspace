# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(lume_miracast LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# D4 Mandatory Tier 2 Feature Gate: strictly OFF by default.
option(LUME_ENABLE_MIRACAST "Enable Tier 2 experimental Miracast adapter plugin" OFF)
option(LUME_MIRACAST_BUILD_TESTS "Build box/miracast unit and loopback integration tests" ON)
option(LUME_MIRACAST_ENABLE_SANITIZERS "Enable ASan + UBSan on supported compilers" OFF)

if(NOT LUME_ENABLE_MIRACAST)
    message(STATUS
        "lume-miracast: DISABLED (LUME_ENABLE_MIRACAST=OFF) — Tier 2 optional experimental plugin isolated; "
        "excluded from default RK3566 APK and non-blocking for v1.0 release. Building zero targets.")
    return()
endif()

message(STATUS
    "lume-miracast: ENABLED (LUME_ENABLE_MIRACAST=ON) — building standalone Tier 2 experimental "
    "Miracast / [MS-MICE] adapter plugin (separate_process, on_demand)")

find_package(Threads REQUIRED)
find_package(OpenSSL 3.2 REQUIRED COMPONENTS SSL Crypto)

set(LUME_MIRACAST_WARNINGS -Wall -Wextra -Werror -Wpedantic)
if(LUME_MIRACAST_ENABLE_SANITIZERS)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

get_filename_component(LUME_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(LUME_RTC_INCLUDE_DIR "${LUME_REPO_ROOT}/rtc/include")
set(LUME_AUDIO_INCLUDE_DIR "${LUME_REPO_ROOT}/box/audio/include")

add_library(lume_miracast STATIC
    src/ms_mice.c
    src/wfd_caps.c
    src/wfd_rtsp.c
    src/wfd_mpegts.c
    src/media_egress.c
    src/miraclecast_bridge.c
    src/control_lifecycle.c
)
target_include_directories(lume_miracast
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${LUME_RTC_INCLUDE_DIR}>
        $<BUILD_INTERFACE:${LUME_AUDIO_INCLUDE_DIR}>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(lume_miracast PUBLIC Threads::Threads)
target_compile_options(lume_miracast PRIVATE ${LUME_MIRACAST_WARNINGS})

add_executable(lume-miracast src/main.c src/serve.c src/mice_dtls.c)
target_include_directories(lume-miracast PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(lume-miracast PRIVATE lume_miracast OpenSSL::SSL OpenSSL::Crypto)
target_compile_options(lume-miracast PRIVATE ${LUME_MIRACAST_WARNINGS})

if(ANDROID)
    set_target_properties(lume_miracast PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_compile_options(lume-miracast PRIVATE -fPIE)
    target_link_options(lume-miracast PRIVATE -pie)
endif()

if(LUME_MIRACAST_BUILD_TESTS AND NOT ANDROID)
    enable_testing()

    set(LUME_MIRACAST_TEST_MATH_LIB "")
    if(NOT APPLE AND NOT WIN32)
        set(LUME_MIRACAST_TEST_MATH_LIB m)
    endif()

    add_executable(test_ms_mice tests/test_ms_mice.c)
    target_include_directories(test_ms_mice PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_ms_mice PRIVATE lume_miracast)
    target_compile_options(test_ms_mice PRIVATE ${LUME_MIRACAST_WARNINGS})
    add_test(NAME miracast_ms_mice COMMAND test_ms_mice)
    set_tests_properties(miracast_ms_mice PROPERTIES TIMEOUT 30)

    add_executable(test_wfd_caps_rtsp tests/test_wfd_caps_rtsp.c)
    target_include_directories(test_wfd_caps_rtsp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_wfd_caps_rtsp PRIVATE lume_miracast)
    target_compile_options(test_wfd_caps_rtsp PRIVATE ${LUME_MIRACAST_WARNINGS})
    add_test(NAME miracast_wfd_caps_rtsp COMMAND test_wfd_caps_rtsp)
    set_tests_properties(miracast_wfd_caps_rtsp PROPERTIES TIMEOUT 30)

    # Loopback integration test linking the real rtc/ local_media_transport + au_receiver
    # and real box/audio/ audio_bus on the receiver side (zero changes to rtc/ or box/audio/).
    add_executable(test_wfd_mpegts_egress
        tests/test_wfd_mpegts_egress.c
        ${LUME_REPO_ROOT}/rtc/src/local_media_transport.c
        ${LUME_REPO_ROOT}/rtc/src/annexb.c
        ${LUME_REPO_ROOT}/rtc/src/tile_qos.c
        ${LUME_REPO_ROOT}/rtc/src/au_receiver.c
        ${LUME_REPO_ROOT}/rtc/src/au_wire.c
        ${LUME_REPO_ROOT}/box/audio/src/audio_bus.c
        ${LUME_REPO_ROOT}/box/audio/src/audio_route_json.c
        ${LUME_REPO_ROOT}/box/audio/src/ring_buffer.c
    )
    target_include_directories(test_wfd_mpegts_egress PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${LUME_REPO_ROOT}/rtc/include
        ${LUME_REPO_ROOT}/rtc/src
        ${LUME_REPO_ROOT}/box/audio/include
        ${LUME_REPO_ROOT}/box/audio/src
    )
    target_link_libraries(test_wfd_mpegts_egress PRIVATE
        lume_miracast
        Threads::Threads
        ${LUME_MIRACAST_TEST_MATH_LIB}
    )
    target_compile_options(test_wfd_mpegts_egress PRIVATE ${LUME_MIRACAST_WARNINGS})
    add_test(NAME miracast_mpegts_egress COMMAND test_wfd_mpegts_egress)
    set_tests_properties(miracast_mpegts_egress PROPERTIES TIMEOUT 60)

    add_executable(test_miraclecast_netmode tests/test_miraclecast_netmode.c)
    target_include_directories(test_miraclecast_netmode PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_miraclecast_netmode PRIVATE lume_miracast)
    target_compile_options(test_miraclecast_netmode PRIVATE ${LUME_MIRACAST_WARNINGS})
    add_test(NAME miracast_netmode COMMAND test_miraclecast_netmode)
    set_tests_properties(miracast_netmode PROPERTIES TIMEOUT 30)

    add_executable(test_consent_lifecycle tests/test_consent_lifecycle.c)
    target_include_directories(test_consent_lifecycle PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(test_consent_lifecycle PRIVATE
        LUME_MIRACAST_MANIFEST_PATH="${CMAKE_CURRENT_SOURCE_DIR}/adapter-manifest.json"
    )
    target_link_libraries(test_consent_lifecycle PRIVATE lume_miracast)
    target_compile_options(test_consent_lifecycle PRIVATE ${LUME_MIRACAST_WARNINGS})
    add_test(NAME miracast_consent_lifecycle COMMAND test_consent_lifecycle)
    set_tests_properties(miracast_consent_lifecycle PROPERTIES TIMEOUT 30)

    # Runs the real binary with invalid and diagnostic CLI configurations.
    add_executable(test_serve_cli tests/test_serve_not_enabled.c)
    target_compile_options(test_serve_cli PRIVATE ${LUME_MIRACAST_WARNINGS})
    add_test(NAME miracast_serve_cli
             COMMAND test_serve_cli $<TARGET_FILE:lume-miracast>)
    set_tests_properties(miracast_serve_cli PROPERTIES TIMEOUT 60)

    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        find_package(Python3 REQUIRED COMPONENTS Interpreter)
        add_test(NAME miracast_serve_loopback
                 COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_serve_loopback.py
                         $<TARGET_FILE:lume-miracast> $<TARGET_FILE:OpenSSL::SSL>)
        set_tests_properties(miracast_serve_loopback PROPERTIES TIMEOUT 45)
    endif()
endif()
