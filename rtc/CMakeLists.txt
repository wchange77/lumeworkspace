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
    target_link_libraries(lume-decode-worker PRIVATE lume_rtc_ipc lume_annexb Threads::Threads)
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

    if(LUME_RTC_LINUX)
        # Offline end-to-end harness; also the on-box benchmark tool (tools/box-bench.sh).
        add_executable(lume-rtc-selftest tests/selftest.c)
        target_link_libraries(lume-rtc-selftest PRIVATE lume_rtc_ipc lume_annexb)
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
