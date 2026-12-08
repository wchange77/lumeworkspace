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

# Dual-fence tile reclamation guard (portable C11).
add_library(lume_tile_fence STATIC src/tile_fence.c)
target_include_directories(lume_tile_fence PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
target_compile_options(lume_tile_fence PRIVATE ${LUME_RTC_WARNINGS})

# Bounded 1-GOP shadow buffer for zero-install streams (<= 4 MiB hard cap).
add_library(lume_gop_shadow STATIC src/gop_shadow.c)
target_include_directories(lume_gop_shadow
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(lume_gop_shadow PRIVATE lume_annexb)
target_compile_options(lume_gop_shadow PRIVATE ${LUME_RTC_WARNINGS})

# Same-host secure low-latency media transport (AF_UNIX SEQPACKET/shm + peer UID auth).
add_library(lume_local_media_transport STATIC src/local_media_transport.c)
target_include_directories(lume_local_media_transport
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(lume_local_media_transport PUBLIC lume_tile_qos Threads::Threads PRIVATE lume_annexb)
target_compile_options(lume_local_media_transport PRIVATE ${LUME_RTC_WARNINGS})

# LAU1 network AU receiver: bring-up transport before MiniRTC (portable POSIX sockets).
add_library(lume_au_receiver STATIC src/au_receiver.c src/au_wire.c)
target_include_directories(lume_au_receiver
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(lume_au_receiver PUBLIC Threads::Threads)
target_compile_options(lume_au_receiver PRIVATE ${LUME_RTC_WARNINGS})

# Bring-up sender for it: streams an Annex-B file, honours key-frame requests.
add_executable(lume-au-send tools/lume_au_send.c)
target_link_libraries(lume-au-send PRIVATE lume_au_receiver lume_annexb)
target_compile_options(lume-au-send PRIVATE ${LUME_RTC_WARNINGS})

# Android box path (ADR-001 rev 4): in-process decode ingress with the
# AMediaCodec -> AImageReader -> AHardwareBuffer backend. Public NDK only, API 28+.
if(ANDROID)
    # Everything below ends up in liblume_rtc.so.
    set_target_properties(lume_frame_ingress lume_annexb lume_tile_qos lume_tile_fence
        lume_gop_shadow lume_local_media_transport lume_au_receiver
        PROPERTIES POSITION_INDEPENDENT_CODE ON)
    add_library(lume_decode_ingress STATIC src/decode_ingress.c src/backend_mediacodec.c)
    set_target_properties(lume_decode_ingress PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_include_directories(lume_decode_ingress
        PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(lume_decode_ingress PRIVATE LUME_HAVE_MEDIACODEC=1)
    target_link_libraries(lume_decode_ingress
        PUBLIC lume_frame_ingress lume_tile_qos lume_gop_shadow Threads::Threads
        PRIVATE lume_annexb mediandk nativewindow)
    target_compile_options(lume_decode_ingress PRIVATE ${LUME_RTC_WARNINGS})

    # liblume_rtc.so: tile C ABI (lume_rtc_android.h) + JNI (org.lumeworkspace.rtc.LumeRtc).
    # Exports only lume_rtc_tile_* and the JNI entry points (android/liblume_rtc.map).
    add_library(lume_rtc_android SHARED src/rtc_android.c src/lume_rtc_jni.c src/tile_scheduler.c)
    set_target_properties(lume_rtc_android PROPERTIES OUTPUT_NAME lume_rtc)
    target_include_directories(lume_rtc_android PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)
    target_link_libraries(lume_rtc_android PRIVATE lume_decode_ingress lume_tile_fence lume_au_receiver lume_annexb)
    target_link_options(lume_rtc_android PRIVATE -Wl,--no-undefined
        -Wl,-z,max-page-size=16384
        -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/android/liblume_rtc.map)
    set_property(TARGET lume_rtc_android APPEND PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/android/liblume_rtc.map)
    target_compile_options(lume_rtc_android PRIVATE ${LUME_RTC_WARNINGS})

    # On-device bench: push_au from files, consume on one thread (rtc/tools/lume_rtc_devbench.c).
    add_executable(lume-rtc-devbench tools/lume_rtc_devbench.c)
    target_link_libraries(lume-rtc-devbench PRIVATE lume_rtc_android Threads::Threads)
    target_link_options(lume-rtc-devbench PRIVATE -Wl,-z,max-page-size=16384)
    target_compile_options(lume-rtc-devbench PRIVATE ${LUME_RTC_WARNINGS})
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
        enable_language(CXX)
        add_executable(test_rtc_headers tests/test_rtc_headers.c tests/test_rtc_headers.cpp)
        set_target_properties(test_rtc_headers PROPERTIES
            CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
        target_include_directories(test_rtc_headers PRIVATE include)
        target_compile_options(test_rtc_headers PRIVATE ${LUME_RTC_WARNINGS})
        add_test(NAME rtc_headers COMMAND test_rtc_headers)

        # The real Android backend and ingress, built against a fake NDK so the
        # AHardwareBuffer lifecycle and QoS behaviour run on Linux/macOS CI.
        add_executable(test_mediacodec_ingress tests/test_mediacodec_ingress.c src/decode_ingress.c
                       src/backend_mediacodec.c src/backend_cpu_shm.c tests/fake_ndk/fake_ndk.c)
        target_include_directories(test_mediacodec_ingress BEFORE PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fake_ndk/include
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fake_ndk
            ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_definitions(test_mediacodec_ingress PRIVATE LUME_HAVE_MEDIACODEC=1 LUME_HAVE_CPU_SHM=1 LUME_DECODE_INGRESS_TEST_HOOK=1)
        target_link_libraries(test_mediacodec_ingress PRIVATE lume_frame_ingress lume_tile_qos lume_gop_shadow lume_annexb
                              Threads::Threads)
        target_compile_options(test_mediacodec_ingress PRIVATE ${LUME_RTC_WARNINGS})
        add_test(NAME mediacodec_ingress COMMAND test_mediacodec_ingress)
        set_tests_properties(mediacodec_ingress PROPERTIES TIMEOUT 60)

        # LAU1 receiver over real loopback sockets, alone and feeding the tile
        # (lume_rtc_android.h -> ingress -> backend) on the fake NDK + cpu_shm.
        add_library(lume_rtc_host STATIC src/rtc_android.c src/decode_ingress.c
                    src/backend_mediacodec.c src/backend_cpu_shm.c src/tile_scheduler.c tests/fake_ndk/fake_ndk.c)
        target_include_directories(lume_rtc_host BEFORE PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fake_ndk/include
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fake_ndk
            ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_definitions(lume_rtc_host PRIVATE LUME_HAVE_MEDIACODEC=1 LUME_HAVE_CPU_SHM=1)
        target_link_libraries(lume_rtc_host PUBLIC lume_au_receiver lume_frame_ingress
                              lume_tile_qos lume_tile_fence lume_gop_shadow lume_annexb Threads::Threads)
        target_compile_options(lume_rtc_host PRIVATE ${LUME_RTC_WARNINGS})

        # Same-host secure local media transport (AF_UNIX + shm + peer UID auth + latest-GOP ring).
        add_executable(test_local_media_transport tests/test_local_media_transport.c src/local_media_transport.c)
        target_include_directories(test_local_media_transport PRIVATE include src)
        target_compile_definitions(test_local_media_transport PRIVATE LUME_LOCAL_MEDIA_TEST_HOOK=1)
        target_link_libraries(test_local_media_transport PRIVATE lume_rtc_host)
        target_compile_options(test_local_media_transport PRIVATE ${LUME_RTC_WARNINGS})
        add_test(NAME local_media_transport COMMAND test_local_media_transport)
        set_tests_properties(local_media_transport PROPERTIES TIMEOUT 60)

        # 1-GOP shadow buffer (<= 4 MiB) + fast catch-up (< 100 ms) + concurrent hide/resume.
        add_executable(test_gop_shadow tests/test_gop_shadow.c)
        target_link_libraries(test_gop_shadow PRIVATE lume_rtc_host)
        target_compile_options(test_gop_shadow PRIVATE ${LUME_RTC_WARNINGS})
        add_test(NAME gop_shadow COMMAND test_gop_shadow)
        set_tests_properties(gop_shadow PROPERTIES TIMEOUT 60)

        # Decoupled 32-slot PTS ring, cpu_shm E2E, RK3566 px/s budget non-ref drop, dual-fence reclamation.
        add_executable(test_pts_and_fence tests/test_pts_and_fence.c)
        target_link_libraries(test_pts_and_fence PRIVATE lume_rtc_host)
        target_compile_options(test_pts_and_fence PRIVATE ${LUME_RTC_WARNINGS})
        add_test(NAME pts_and_fence COMMAND test_pts_and_fence)
        set_tests_properties(pts_and_fence PROPERTIES TIMEOUT 60)

        add_executable(test_au_receiver tests/test_au_receiver.c)
        target_link_libraries(test_au_receiver PRIVATE lume_rtc_host)
        target_compile_options(test_au_receiver PRIVATE ${LUME_RTC_WARNINGS})
        add_test(NAME au_receiver COMMAND test_au_receiver)
        set_tests_properties(au_receiver PROPERTIES TIMEOUT 60)

        # The receiver again, with its test seam, for hide races inside one fragment.
        add_executable(test_au_receiver_hide tests/test_au_receiver_hide.c src/au_receiver.c src/au_wire.c)
        target_include_directories(test_au_receiver_hide PRIVATE include src)
        target_compile_definitions(test_au_receiver_hide PRIVATE LUME_AU_RECEIVER_TEST_HOOK=1)
        target_link_libraries(test_au_receiver_hide PRIVATE Threads::Threads)
        target_compile_options(test_au_receiver_hide PRIVATE ${LUME_RTC_WARNINGS})
        add_test(NAME au_receiver_hide COMMAND test_au_receiver_hide)
        set_tests_properties(au_receiver_hide PROPERTIES TIMEOUT 60)

        add_executable(test_tile_scheduler tests/test_tile_scheduler.c)
        target_link_libraries(test_tile_scheduler PRIVATE lume_rtc_host)
        target_compile_options(test_tile_scheduler PRIVATE ${LUME_RTC_WARNINGS})
        add_test(NAME tile_scheduler COMMAND test_tile_scheduler)
        set_tests_properties(tile_scheduler PROPERTIES TIMEOUT 60)

        add_executable(test_network_lab tests/test_network_lab.c)
        target_link_libraries(test_network_lab PRIVATE lume_rtc_host)
        target_compile_options(test_network_lab PRIVATE ${LUME_RTC_WARNINGS})
        add_test(NAME network_lab COMMAND test_network_lab)
        set_tests_properties(network_lab PROPERTIES TIMEOUT 60)

        add_executable(test_au_corpus tests/test_au_corpus.c)
        target_link_libraries(test_au_corpus PRIVATE lume_au_receiver)
        target_compile_options(test_au_corpus PRIVATE ${LUME_RTC_WARNINGS})
        add_test(NAME au_corpus COMMAND test_au_corpus)
        set_tests_properties(au_corpus PROPERTIES TIMEOUT 60)

        # The JNI layer (handle table, argument checks, records) with a fake
        # JNIEnv, when a JDK's <jni.h> is available (CI runners have one).
        find_package(JNI QUIET)
        if(JAVA_INCLUDE_PATH AND JAVA_INCLUDE_PATH2)
            add_executable(test_rtc_jni tests/test_rtc_jni.c)
            target_include_directories(test_rtc_jni SYSTEM PRIVATE ${JAVA_INCLUDE_PATH} ${JAVA_INCLUDE_PATH2})
            target_link_libraries(test_rtc_jni PRIVATE lume_rtc_host)
            target_compile_options(test_rtc_jni PRIVATE ${LUME_RTC_WARNINGS})
            add_test(NAME rtc_jni COMMAND test_rtc_jni)
            set_tests_properties(rtc_jni PROPERTIES TIMEOUT 60)
        else()
            message(STATUS "lume rtc: no JDK <jni.h> found; the JNI host test is skipped")
        endif()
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
