# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(lume_capture LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(LUME_CAPTURE_BUILD_TESTS "Build box/capture unit and integration tests" ON)
option(LUME_CAPTURE_ENABLE_SANITIZERS "Enable ASan + UBSan on supported compilers" OFF)

find_package(Threads REQUIRED)
find_library(LUME_CAPTURE_MATH_LIB m)

set(LUME_CAPTURE_WARNINGS -Wall -Wextra -Werror -Wpedantic)
if(LUME_CAPTURE_ENABLE_SANITIZERS)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

set(LUME_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")

# Canonical shared Contract 1 / D2 dual-fence / local media transport / ESP-HID sources
# (compiled directly without duplicating protocol logic or touching core build files).
set(LUME_CAPTURE_SHARED_RTC_SOURCES
    ${LUME_REPO_ROOT}/rtc/src/frame_pool.c
    ${LUME_REPO_ROOT}/rtc/src/tile_fence.c
    ${LUME_REPO_ROOT}/rtc/src/annexb.c
    ${LUME_REPO_ROOT}/rtc/src/tile_qos.c
    ${LUME_REPO_ROOT}/rtc/src/au_wire.c
    ${LUME_REPO_ROOT}/rtc/src/local_media_transport.c
)

set(LUME_CAPTURE_SHARED_ESPHID_SOURCES
    ${LUME_REPO_ROOT}/hw/esp-hid/src/lume_ehid_frame.c
    ${LUME_REPO_ROOT}/hw/esp-hid/src/lume_ehid_hid.c
    ${LUME_REPO_ROOT}/hw/esp-hid/src/lume_ehid_bridge.c
)

add_library(lume_capture STATIC
    src/capture_lifecycle.c
    src/capture_backend_common.c
    src/capture_backend_virtual.c
    src/capture_backend_v4l2.c
    src/esp_hid_binder.c
    offline/iphone_usb.c
    offline/ipv4ll_mdns.c
    offline/offline_guidance.c
    ${LUME_CAPTURE_SHARED_RTC_SOURCES}
    ${LUME_CAPTURE_SHARED_ESPHID_SOURCES}
)
target_include_directories(lume_capture
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${LUME_REPO_ROOT}/rtc/include>
        $<BUILD_INTERFACE:${LUME_REPO_ROOT}/hw/esp-hid/include>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${LUME_REPO_ROOT}/rtc/src
)
target_link_libraries(lume_capture PUBLIC Threads::Threads)
if(LUME_CAPTURE_MATH_LIB)
    target_link_libraries(lume_capture PUBLIC ${LUME_CAPTURE_MATH_LIB})
endif()
target_compile_options(lume_capture PRIVATE ${LUME_CAPTURE_WARNINGS})

add_library(lume_adapter_sandbox STATIC
    ${LUME_REPO_ROOT}/box/sandbox/src/lume_adapter_sandbox.c
)
target_include_directories(lume_adapter_sandbox
    PUBLIC
        $<BUILD_INTERFACE:${LUME_REPO_ROOT}/box/include>
)
target_compile_options(lume_adapter_sandbox PRIVATE ${LUME_CAPTURE_WARNINGS})

add_executable(lume-sandbox-exec
    ${LUME_REPO_ROOT}/box/sandbox/src/lume_sandbox_exec.c
)
target_link_libraries(lume-sandbox-exec PRIVATE lume_adapter_sandbox)
target_compile_options(lume-sandbox-exec PRIVATE ${LUME_CAPTURE_WARNINGS})

add_executable(lume-capture src/main_capture.c)
target_include_directories(lume-capture PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(lume-capture PRIVATE lume_capture lume_adapter_sandbox)
target_compile_options(lume-capture PRIVATE ${LUME_CAPTURE_WARNINGS})

add_executable(lume-offline-net offline/main_offline_net.c)
target_include_directories(lume-offline-net PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(lume-offline-net PRIVATE lume_capture)
target_compile_options(lume-offline-net PRIVATE ${LUME_CAPTURE_WARNINGS})

if(LUME_CAPTURE_BUILD_TESTS AND NOT ANDROID)
    enable_testing()

    add_executable(test_capture_lifecycle tests/test_capture_lifecycle.c)
    target_include_directories(test_capture_lifecycle PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(test_capture_lifecycle PRIVATE
        LUME_CAPTURE_MANIFEST_PATH="${CMAKE_CURRENT_SOURCE_DIR}/adapter-manifest.json")
    target_link_libraries(test_capture_lifecycle PRIVATE lume_capture)
    target_compile_options(test_capture_lifecycle PRIVATE ${LUME_CAPTURE_WARNINGS})
    add_test(NAME capture_lifecycle COMMAND test_capture_lifecycle)
    set_tests_properties(capture_lifecycle PROPERTIES TIMEOUT 30)

    add_executable(test_capture_backend_fence tests/test_capture_backend_fence.c)
    target_include_directories(test_capture_backend_fence PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${LUME_REPO_ROOT}/rtc/src)
    target_link_libraries(test_capture_backend_fence PRIVATE lume_capture Threads::Threads)
    target_compile_options(test_capture_backend_fence PRIVATE ${LUME_CAPTURE_WARNINGS})
    add_test(NAME capture_backend_fence COMMAND test_capture_backend_fence)
    set_tests_properties(capture_backend_fence PROPERTIES TIMEOUT 60)

    add_executable(test_esp_hid_binder tests/test_esp_hid_binder.c)
    target_include_directories(test_esp_hid_binder PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_esp_hid_binder PRIVATE lume_capture)
    target_compile_options(test_esp_hid_binder PRIVATE ${LUME_CAPTURE_WARNINGS})
    add_test(NAME esp_hid_binder COMMAND test_esp_hid_binder)
    set_tests_properties(esp_hid_binder PROPERTIES TIMEOUT 30)

    # Drives the real run loop (src/main_capture.c, main renamed) against the real
    # dongle firmware session logic.
    add_executable(test_capture_bus_loss
        tests/test_capture_bus_loss.c
        ${LUME_REPO_ROOT}/hw/esp-hid/src/lume_ehid_hid.c)
    target_include_directories(test_capture_bus_loss PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_capture_bus_loss PRIVATE
        lume_capture lume_adapter_sandbox Threads::Threads)
    target_compile_options(test_capture_bus_loss PRIVATE ${LUME_CAPTURE_WARNINGS})
    add_test(NAME capture_bus_loss COMMAND test_capture_bus_loss)
    set_tests_properties(capture_bus_loss PROPERTIES TIMEOUT 60)

    add_executable(test_offline_net tests/test_offline_net.c)
    target_include_directories(test_offline_net PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_offline_net PRIVATE lume_capture Threads::Threads)
    target_compile_options(test_offline_net PRIVATE ${LUME_CAPTURE_WARNINGS})
    add_test(NAME offline_net COMMAND test_offline_net)
    set_tests_properties(offline_net PROPERTIES TIMEOUT 30)

    add_executable(test_sandbox_security
        ${LUME_REPO_ROOT}/box/sandbox/tests/test_sandbox_security.c
    )
    target_link_libraries(test_sandbox_security PRIVATE lume_adapter_sandbox Threads::Threads)
    target_compile_options(test_sandbox_security PRIVATE ${LUME_CAPTURE_WARNINGS})
    target_compile_definitions(test_sandbox_security PRIVATE
        LUME_SANDBOX_EXEC_BIN="$<TARGET_FILE:lume-sandbox-exec>"
    )
    add_test(NAME sandbox_security COMMAND test_sandbox_security)
    set_tests_properties(sandbox_security PROPERTIES TIMEOUT 60)

    add_executable(test_sandbox_capture_e2e
        ${LUME_REPO_ROOT}/box/sandbox/tests/test_sandbox_capture_e2e.c
    )
    target_include_directories(test_sandbox_capture_e2e PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${LUME_REPO_ROOT}/rtc/src)
    target_link_libraries(test_sandbox_capture_e2e PRIVATE
        lume_capture lume_adapter_sandbox Threads::Threads)
    target_compile_options(test_sandbox_capture_e2e PRIVATE ${LUME_CAPTURE_WARNINGS})
    target_compile_definitions(test_sandbox_capture_e2e PRIVATE
        LUME_SANDBOX_EXEC_BIN="$<TARGET_FILE:lume-sandbox-exec>"
        LUME_CAPTURE_BIN="$<TARGET_FILE:lume-capture>"
    )
    add_test(NAME sandbox_capture_e2e COMMAND test_sandbox_capture_e2e)
    set_tests_properties(sandbox_capture_e2e PROPERTIES TIMEOUT 60)
endif()
