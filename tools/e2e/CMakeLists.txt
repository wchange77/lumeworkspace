# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(lume_e2e_tools LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(LUME_E2E_ENABLE_SANITIZERS "Enable ASan + UBSan for headless E2E C11 binaries" ON)

find_package(Threads REQUIRED)

set(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")
set(LUME_E2E_WARNINGS -Wall -Wextra -Werror -Wpedantic)

if(LUME_E2E_ENABLE_SANITIZERS)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

set(LUME_E2E_MATH_LIB "")
if(NOT APPLE AND NOT WIN32)
    set(LUME_E2E_MATH_LIB m)
endif()

# Real rtc/ C11 library stack (no mock stubs; headless cpu_shm decode backend).
add_library(lume_e2e_rtc_core STATIC
    ${REPO_ROOT}/rtc/src/frame_pool.c
    ${REPO_ROOT}/rtc/src/annexb.c
    ${REPO_ROOT}/rtc/src/tile_qos.c
    ${REPO_ROOT}/rtc/src/tile_fence.c
    ${REPO_ROOT}/rtc/src/gop_shadow.c
    ${REPO_ROOT}/rtc/src/au_wire.c
    ${REPO_ROOT}/rtc/src/au_receiver.c
    ${REPO_ROOT}/rtc/src/tile_scheduler.c
    ${REPO_ROOT}/rtc/src/decode_ingress.c
    ${REPO_ROOT}/rtc/src/backend_cpu_shm.c
    ${REPO_ROOT}/rtc/src/local_media_transport.c
    ${REPO_ROOT}/rtc/src/rtc_android.c
)
target_compile_definitions(lume_e2e_rtc_core PRIVATE LUME_HAVE_CPU_SHM=1)
target_include_directories(lume_e2e_rtc_core
    PUBLIC ${REPO_ROOT}/rtc/include
    PRIVATE ${REPO_ROOT}/rtc/src
)
target_link_libraries(lume_e2e_rtc_core PUBLIC Threads::Threads)
target_compile_options(lume_e2e_rtc_core PRIVATE ${LUME_E2E_WARNINGS})

add_executable(lume-e2e-rtc e2e_rtc.c)
target_link_libraries(lume-e2e-rtc PRIVATE lume_e2e_rtc_core Threads::Threads)
target_compile_options(lume-e2e-rtc PRIVATE ${LUME_E2E_WARNINGS})

add_executable(lume-e2e-media-tx e2e_media_tx.c)
target_link_libraries(lume-e2e-media-tx PRIVATE lume_e2e_rtc_core Threads::Threads)
target_compile_options(lume-e2e-media-tx PRIVATE ${LUME_E2E_WARNINGS})

# Real box/audio/ C11 library stack (with null pull backend for headless CI).
add_library(lume_e2e_audio_core STATIC
    ${REPO_ROOT}/box/audio/src/ring_buffer.c
    ${REPO_ROOT}/box/audio/src/audio_bus.c
    ${REPO_ROOT}/box/audio/src/audio_route_json.c
    ${REPO_ROOT}/box/audio/src/backend_aaudio.c
    ${REPO_ROOT}/box/audio/src/backend_pipewire.c
    ${REPO_ROOT}/box/audio/src/backend_alsa.c
    ${REPO_ROOT}/box/audio/src/backend_null.c
    ${REPO_ROOT}/box/audio/src/backend_select.c
)
target_include_directories(lume_e2e_audio_core
    PUBLIC ${REPO_ROOT}/box/audio/include
    PRIVATE ${REPO_ROOT}/box/audio/src
)
target_link_libraries(lume_e2e_audio_core
    PUBLIC Threads::Threads
    PRIVATE ${CMAKE_DL_LIBS} ${LUME_E2E_MATH_LIB}
)
target_compile_options(lume_e2e_audio_core PRIVATE ${LUME_E2E_WARNINGS})

add_executable(lume-e2e-box-audio e2e_box_audio.c)
target_link_libraries(lume-e2e-box-audio PRIVATE lume_e2e_audio_core Threads::Threads ${LUME_E2E_MATH_LIB})
target_compile_options(lume-e2e-box-audio PRIVATE ${LUME_E2E_WARNINGS})
