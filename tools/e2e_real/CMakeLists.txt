# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(lume_e2e_real LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(LUME_E2E_REAL_ENABLE_SANITIZERS "Enable ASan + UBSan (+ LSan on Linux) for real-adapter E2E binaries" ON)

find_package(Threads REQUIRED)

get_filename_component(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(LUME_E2E_REAL_WARNINGS -Wall -Wextra -Werror -Wpedantic)

if(LUME_E2E_REAL_ENABLE_SANITIZERS)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

set(LUME_E2E_REAL_MATH_LIB "")
if(NOT APPLE AND NOT WIN32)
    set(LUME_E2E_REAL_MATH_LIB m)
endif()

# Build real production C11 adapter static libraries (with sanitizers inherited).
set(LUME_STREAM_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LUME_ENABLE_MIRACAST ON CACHE BOOL "" FORCE)
set(LUME_MIRACAST_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(LUME_MOONLIGHT_BUILD_TESTS OFF CACHE BOOL "" FORCE)

add_subdirectory("${REPO_ROOT}/box/stream" "${CMAKE_CURRENT_BINARY_DIR}/box_stream")
add_subdirectory("${REPO_ROOT}/box/miracast" "${CMAKE_CURRENT_BINARY_DIR}/box_miracast")
add_subdirectory("${REPO_ROOT}/box/moonlight" "${CMAKE_CURRENT_BINARY_DIR}/box_moonlight")

# Real box/audio/ C11 library stack + null backend for headless LAF1 mixer host.
add_library(lume_e2e_real_audio_core STATIC
    ${REPO_ROOT}/box/audio/src/ring_buffer.c
    ${REPO_ROOT}/box/audio/src/audio_bus.c
    ${REPO_ROOT}/box/audio/src/audio_route_json.c
    ${REPO_ROOT}/box/audio/src/backend_aaudio.c
    ${REPO_ROOT}/box/audio/src/backend_pipewire.c
    ${REPO_ROOT}/box/audio/src/backend_alsa.c
    ${REPO_ROOT}/box/audio/src/backend_null.c
    ${REPO_ROOT}/box/audio/src/backend_select.c
)
target_include_directories(lume_e2e_real_audio_core
    PUBLIC ${REPO_ROOT}/box/audio/include
    PRIVATE ${REPO_ROOT}/box/audio/src
)
target_link_libraries(lume_e2e_real_audio_core
    PUBLIC Threads::Threads
    PRIVATE ${CMAKE_DL_LIBS} ${LUME_E2E_REAL_MATH_LIB}
)
target_compile_options(lume_e2e_real_audio_core PRIVATE ${LUME_E2E_REAL_WARNINGS})

# 1. Real box/audio mixer + canonical little-endian LAF1 AF_UNIX receiver.
add_executable(lume-real-box-audio real_box_audio.c)
target_link_libraries(lume-real-box-audio PRIVATE
    lume_e2e_real_audio_core
    Threads::Threads
    ${LUME_E2E_REAL_MATH_LIB}
)
target_compile_options(lume-real-box-audio PRIVATE ${LUME_E2E_REAL_WARNINGS})

# 2. Real box/stream adapter driver (MediaMTX + FFmpeg pull + AirPlay handoff + DLNA DMR).
add_executable(lume-real-stream real_stream_adapter.c)
target_include_directories(lume-real-stream PRIVATE ${REPO_ROOT}/box/stream/src)
target_link_libraries(lume-real-stream PRIVATE
    lume_stream
    Threads::Threads
    ${LUME_E2E_REAL_MATH_LIB}
)
target_compile_options(lume-real-stream PRIVATE ${LUME_E2E_REAL_WARNINGS})

# 3. Real box/airplay adapter driver (clean-room ALAC + AAC callback + D2 video + URL handoff + trusted store).
add_executable(lume-real-airplay
    real_airplay_adapter.c
    ${REPO_ROOT}/box/airplay/airplay_audio.c
    ${REPO_ROOT}/box/airplay/airplay_video_url.c
    ${REPO_ROOT}/box/airplay/airplay_local_transport.c
    ${REPO_ROOT}/box/airplay/airplay_trusted_clients.c
)
target_include_directories(lume-real-airplay PRIVATE
    ${REPO_ROOT}/box/airplay
    ${REPO_ROOT}/box/audio/include
    ${REPO_ROOT}/rtc/include
)
target_link_libraries(lume-real-airplay PRIVATE
    Threads::Threads
    ${LUME_E2E_REAL_MATH_LIB}
)
target_compile_options(lume-real-airplay PRIVATE ${LUME_E2E_REAL_WARNINGS})

# 4. Real box/miracast adapter driver ([MS-MICE] TCP PIN + WFD RTSP M1-M7/M8 + RTP/MPEG-TS + D2/LAF1).
add_executable(lume-real-miracast real_miracast_adapter.c)
target_include_directories(lume-real-miracast PRIVATE ${REPO_ROOT}/box/miracast/src)
target_link_libraries(lume-real-miracast PRIVATE
    lume_miracast
    Threads::Threads
    ${LUME_E2E_REAL_MATH_LIB}
)
target_compile_options(lume-real-miracast PRIVATE ${LUME_E2E_REAL_WARNINGS})

# 5. Real box/moonlight adapter driver (4-digit PIN + HMAC + 0700/0600 trust store + TCP Sunshine peer + D2/LAF1 + anti-stuck-key).
add_executable(lume-real-moonlight real_moonlight_adapter.c)
target_include_directories(lume-real-moonlight PRIVATE ${REPO_ROOT}/box/moonlight/src)
target_link_libraries(lume-real-moonlight PRIVATE
    lume_moonlight
    Threads::Threads
    ${LUME_E2E_REAL_MATH_LIB}
)
target_compile_options(lume-real-moonlight PRIVATE ${LUME_E2E_REAL_WARNINGS})
