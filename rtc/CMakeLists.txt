# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(lume_rtc LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(LUME_RTC_BUILD_TESTS "Build rtc/ unit tests and the offline self-test harness" ON)
option(LUME_RTC_ENABLE_SANITIZERS "Enable ASan + UBSan on supported compilers" OFF)
set(LUME_RTC_WITH_RKMPP "AUTO" CACHE STRING "RKMPP backend for lume-decode-worker: AUTO, ON or OFF")

find_package(Threads REQUIRED)

set(LUME_RTC_WARNINGS -Wall -Wextra -Werror -Wpedantic)
if(LUME_RTC_ENABLE_SANITIZERS)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

# Contract 1 bounded frame pool (portable C11 + pthreads).
add_library(lume_frame_ingress STATIC src/frame_pool.c)
target_include_directories(lume_frame_ingress PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_link_libraries(lume_frame_ingress PUBLIC Threads::Threads)
target_compile_options(lume_frame_ingress PRIVATE ${LUME_RTC_WARNINGS})

# Annex-B access-unit splitter (portable).
add_library(lume_annexb STATIC src/annexb.c)
target_include_directories(lume_annexb PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>)
target_compile_options(lume_annexb PRIVATE ${LUME_RTC_WARNINGS})

# Per-tile QoS controller: Contract 3 visibility -> IDR gate, retries, pool pause (portable).
add_library(lume_tile_qos STATIC src/tile_qos.c)
target_include_directories(lume_tile_qos PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_options(lume_tile_qos PRIVATE ${LUME_RTC_WARNINGS})

# Android box path (ADR-001 rev 4): in-process decode ingress with the
# AMediaCodec -> AImageReader -> AHardwareBuffer backend. Public NDK only, API 28+.
if(ANDROID)
    add_library(lume_decode_ingress STATIC src/decode_ingress.c src/backend_mediacodec.c)
    target_include_directories(lume_decode_ingress
        PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(lume_decode_ingress PRIVATE LUME_HAVE_MEDIACODEC=1)
    target_link_libraries(lume_decode_ingress
        PUBLIC lume_frame_ingress lume_tile_qos Threads::Threads
        PRIVATE lume_annexb mediandk nativewindow)
    target_compile_options(lume_decode_ingress PRIVATE ${LUME_RTC_WARNINGS})
endif()

set(LUME_RTC_LINUX OFF)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(LUME_RTC_LINUX ON)

    # Renderer-side ingress bridge + wire helpers (lume_rtc_wire.h).
    add_library(lume_rtc_ipc STATIC src/wire.c src/ingress_bridge.c)
    target_include_directories(lume_rtc_ipc
        PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(lume_rtc_ipc PUBLIC lume_frame_ingress Threads::Threads)
    target_compile_options(lume_rtc_ipc PRIVATE ${LUME_RTC_WARNINGS})

    # Isolated decode worker (ADR-001 A1). The only binary that touches vendor decode libraries.
    add_executable(lume-decode-worker src/decode_worker.c src/backend_null.c)
    target_link_libraries(lume-decode-worker PRIVATE lume_rtc_ipc lume_annexb lume_tile_qos Threads::Threads)
    target_compile_options(lume-decode-worker PRIVATE ${LUME_RTC_WARNINGS})

    if(NOT LUME_RTC_WITH_RKMPP STREQUAL "OFF")
        find_path(RKMPP_INCLUDE_DIR rockchip/rk_mpi.h)
        # Shared library only: vendor code is never linked statically.
        find_library(RKMPP_LIBRARY NAMES librockchip_mpp.so librockchip_mpp.so.1)
        if(RKMPP_INCLUDE_DIR AND RKMPP_LIBRARY)
            message(STATUS "lume rtc: RKMPP backend enabled (${RKMPP_LIBRARY})")
            target_sources(lume-decode-worker PRIVATE src/backend_rkmpp.c)
            target_compile_definitions(lume-decode-worker PRIVATE LUME_HAVE_RKMPP=1)
            target_include_directories(lume-decode-worker SYSTEM PRIVATE ${RKMPP_INCLUDE_DIR})
            target_link_libraries(lume-decode-worker PRIVATE ${RKMPP_LIBRARY})
        elseif(LUME_RTC_WITH_RKMPP STREQUAL "ON")
            message(FATAL_ERROR "LUME_RTC_WITH_RKMPP=ON but rockchip/rk_mpi.h or librockchip_mpp.so was not found")
        else()
            message(STATUS "lume rtc: RKMPP not found; lume-decode-worker has the test backend only")
        endif()
    endif()
endif()

if(LUME_RTC_BUILD_TESTS)
    enable_testing()

    add_executable(test_frame_pool tests/test_frame_pool.c)
    target_link_libraries(test_frame_pool PRIVATE lume_frame_ingress)
    target_compile_options(test_frame_pool PRIVATE ${LUME_RTC_WARNINGS})
    add_test(NAME frame_pool COMMAND test_frame_pool)

    add_executable(test_annexb tests/test_annexb.c)
    target_link_libraries(test_annexb PRIVATE lume_annexb)
    target_compile_options(test_annexb PRIVATE ${LUME_RTC_WARNINGS})
    add_test(NAME annexb COMMAND test_annexb)

    add_executable(test_tile_qos tests/test_tile_qos.c)
    target_link_libraries(test_tile_qos PRIVATE lume_tile_qos)
    target_compile_options(test_tile_qos PRIVATE ${LUME_RTC_WARNINGS})
    add_test(NAME tile_qos COMMAND test_tile_qos)

    if(NOT ANDROID)
        # The real Android backend and ingress, built against a fake NDK so the
        # AHardwareBuffer lifecycle and QoS behaviour run on Linux/macOS CI.
        add_executable(test_mediacodec_ingress tests/test_mediacodec_ingress.c src/decode_ingress.c
                       src/backend_mediacodec.c tests/fake_ndk/fake_ndk.c)
        target_include_directories(test_mediacodec_ingress BEFORE PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fake_ndk/include
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fake_ndk
            ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_definitions(test_mediacodec_ingress PRIVATE LUME_HAVE_MEDIACODEC=1 LUME_DECODE_INGRESS_TEST_HOOK=1)
        target_link_libraries(test_mediacodec_ingress PRIVATE lume_frame_ingress lume_tile_qos lume_annexb
                              Threads::Threads)
        target_compile_options(test_mediacodec_ingress PRIVATE ${LUME_RTC_WARNINGS})
        add_test(NAME mediacodec_ingress COMMAND test_mediacodec_ingress)
        set_tests_properties(mediacodec_ingress PROPERTIES TIMEOUT 60)
    endif()

    if(LUME_RTC_LINUX)
        # Offline end-to-end harness; also the on-box benchmark tool (tools/box-bench.sh).
        add_executable(lume-rtc-selftest tests/selftest.c)
        target_link_libraries(lume-rtc-selftest PRIVATE lume_rtc_ipc lume_annexb lume_tile_qos)
        target_include_directories(lume-rtc-selftest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_options(lume-rtc-selftest PRIVATE ${LUME_RTC_WARNINGS})
        add_dependencies(lume-rtc-selftest lume-decode-worker)
        foreach(codec h264 h265)
            add_test(NAME selftest_ci_${codec}
                COMMAND lume-rtc-selftest --scenario ci --backend null --codec ${codec}
                        --worker $<TARGET_FILE:lume-decode-worker>)
            set_tests_properties(selftest_ci_${codec} PROPERTIES TIMEOUT 60)
        endforeach()
        # IPC edge cases: 0-byte SCM_RIGHTS, duplicate seq, release backlog wakeup and drain.
        add_executable(test_ipc tests/test_ipc.c)
        target_link_libraries(test_ipc PRIVATE lume_rtc_ipc)
        target_compile_options(test_ipc PRIVATE ${LUME_RTC_WARNINGS})
        add_dependencies(test_ipc lume-decode-worker)
        add_test(NAME ipc COMMAND test_ipc $<TARGET_FILE:lume-decode-worker>)
        set_tests_properties(ipc PROPERTIES TIMEOUT 60)

        add_test(NAME selftest_loss
            COMMAND lume-rtc-selftest --scenario focus --duration-s 3 --drop-every 40 --idr-delay-ms 20
                    --verify 1 --worker $<TARGET_FILE:lume-decode-worker>)
        set_tests_properties(selftest_loss PROPERTIES TIMEOUT 60)
    endif()
endif()
