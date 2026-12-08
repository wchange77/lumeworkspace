# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(lume_stream LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(LUME_STREAM_BUILD_TESTS "Build box/stream unit, mock, and loopback tests" ON)
option(LUME_STREAM_ENABLE_SANITIZERS "Enable ASan + UBSan on supported compilers" OFF)

find_package(Threads REQUIRED)

set(LUME_STREAM_MATH_LIB "")
if(NOT APPLE AND NOT WIN32)
    set(LUME_STREAM_MATH_LIB m)
endif()

set(LUME_STREAM_WARNINGS -Wall -Wextra -Werror -Wpedantic)
if(LUME_STREAM_ENABLE_SANITIZERS)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

get_filename_component(LUME_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)

# Isolated separate-process stream/DLNA adapter library (Contract 6).
# Uses only portable C11 + POSIX + LumeWorkspace's own D2 transport and Contract 5 audio bus;
# never statically links upstream GPL/APSL libraries (MediaMTX/FFmpeg run as separate subprocesses).
add_library(lume_stream STATIC
    src/json_util.c
    src/url_validate.c
    src/lifecycle.c
    src/mediamtx_mgr.c
    src/ffmpeg_pull.c
    src/video_egress.c
    src/audio_egress.c
    src/airplay_handoff.c
    src/dlna_ssdp.c
    src/dlna_soap.c
    src/dlna_dmr.c
    src/discovery.c
    ${LUME_REPO_ROOT}/rtc/src/local_media_transport.c
    ${LUME_REPO_ROOT}/rtc/src/annexb.c
    ${LUME_REPO_ROOT}/rtc/src/tile_qos.c
    ${LUME_REPO_ROOT}/box/audio/src/ring_buffer.c
    ${LUME_REPO_ROOT}/box/audio/src/audio_bus.c
    ${LUME_REPO_ROOT}/box/audio/src/audio_route_json.c
)
target_include_directories(lume_stream
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${LUME_REPO_ROOT}/rtc/include>
        $<BUILD_INTERFACE:${LUME_REPO_ROOT}/box/audio/include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${LUME_REPO_ROOT}/rtc/src
        ${LUME_REPO_ROOT}/box/audio/src
)
target_link_libraries(lume_stream PUBLIC Threads::Threads ${LUME_STREAM_MATH_LIB})
target_compile_options(lume_stream PRIVATE ${LUME_STREAM_WARNINGS})

add_executable(lume-stream src/main.c)
target_include_directories(lume-stream PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(lume-stream PRIVATE lume_stream)
target_compile_options(lume-stream PRIVATE ${LUME_STREAM_WARNINGS})

add_executable(lume-dlna-dmr src/dlna_main.c)
target_include_directories(lume-dlna-dmr PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(lume-dlna-dmr PRIVATE lume_stream)
target_compile_options(lume-dlna-dmr PRIVATE ${LUME_STREAM_WARNINGS})

if(ANDROID)
    set_target_properties(lume_stream lume-stream lume-dlna-dmr PROPERTIES
        POSITION_INDEPENDENT_CODE ON)
    target_compile_options(lume-stream PRIVATE -fPIE)
    target_link_options(lume-stream PRIVATE -pie)
    target_compile_options(lume-dlna-dmr PRIVATE -fPIE)
    target_link_options(lume-dlna-dmr PRIVATE -pie)
endif()

if(LUME_STREAM_BUILD_TESTS AND NOT ANDROID)
    enable_testing()

    add_executable(test_url_and_ffmpeg tests/test_url_and_ffmpeg.c)
    target_include_directories(test_url_and_ffmpeg PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_url_and_ffmpeg PRIVATE lume_stream)
    target_compile_options(test_url_and_ffmpeg PRIVATE ${LUME_STREAM_WARNINGS})
    add_test(NAME url_and_ffmpeg COMMAND test_url_and_ffmpeg)
    set_tests_properties(url_and_ffmpeg PROPERTIES TIMEOUT 30)

    add_executable(test_mediamtx tests/test_mediamtx.c)
    target_include_directories(test_mediamtx PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_mediamtx PRIVATE lume_stream Threads::Threads)
    target_compile_options(test_mediamtx PRIVATE ${LUME_STREAM_WARNINGS})
    add_test(NAME mediamtx COMMAND test_mediamtx)
    set_tests_properties(mediamtx PROPERTIES TIMEOUT 30)

    add_executable(test_dlna_dmr tests/test_dlna_dmr.c)
    target_include_directories(test_dlna_dmr PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_dlna_dmr PRIVATE lume_stream Threads::Threads)
    target_compile_options(test_dlna_dmr PRIVATE ${LUME_STREAM_WARNINGS})
    add_test(NAME dlna_dmr COMMAND test_dlna_dmr)
    set_tests_properties(dlna_dmr PROPERTIES TIMEOUT 30)

    add_executable(test_handoff_and_discovery tests/test_handoff_and_discovery.c)
    target_include_directories(test_handoff_and_discovery PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_handoff_and_discovery PRIVATE lume_stream Threads::Threads)
    target_compile_options(test_handoff_and_discovery PRIVATE ${LUME_STREAM_WARNINGS})
    add_test(NAME handoff_and_discovery COMMAND test_handoff_and_discovery)
    set_tests_properties(handoff_and_discovery PROPERTIES TIMEOUT 30)

    # Drives the real daemons: in v0.6.0 a peer must get "not enabled", never a success.
    add_executable(test_daemons_not_enabled tests/test_daemons_not_enabled.c)
    target_include_directories(test_daemons_not_enabled PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_daemons_not_enabled PRIVATE lume_stream)
    target_compile_options(test_daemons_not_enabled PRIVATE ${LUME_STREAM_WARNINGS})
    add_test(NAME daemons_not_enabled
             COMMAND test_daemons_not_enabled $<TARGET_FILE:lume-stream> $<TARGET_FILE:lume-dlna-dmr>)
    set_tests_properties(daemons_not_enabled PROPERTIES TIMEOUT 60)

    add_executable(test_media_egress
        tests/test_media_egress.c
        ${LUME_REPO_ROOT}/rtc/src/au_wire.c
    )
    target_include_directories(test_media_egress PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${LUME_REPO_ROOT}/rtc/include
        ${LUME_REPO_ROOT}/rtc/src
        ${LUME_REPO_ROOT}/box/audio/include
    )
    target_link_libraries(test_media_egress PRIVATE lume_stream Threads::Threads)
    target_compile_options(test_media_egress PRIVATE ${LUME_STREAM_WARNINGS})
    add_test(NAME media_egress COMMAND test_media_egress)
    set_tests_properties(media_egress PROPERTIES TIMEOUT 30)

    add_executable(test_lifecycle tests/test_lifecycle.c)
    target_include_directories(test_lifecycle PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(test_lifecycle PRIVATE
        LUME_STREAM_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
    target_link_libraries(test_lifecycle PRIVATE lume_stream)
    target_compile_options(test_lifecycle PRIVATE ${LUME_STREAM_WARNINGS})
    add_test(NAME lifecycle COMMAND test_lifecycle)
    set_tests_properties(lifecycle PROPERTIES TIMEOUT 30)
endif()
