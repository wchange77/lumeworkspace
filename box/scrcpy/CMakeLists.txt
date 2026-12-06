# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(lume_scrcpy LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(LUME_SCRCPY_BUILD_TESTS "Build box/scrcpy unit and TCP loopback integration tests" ON)
option(LUME_SCRCPY_ENABLE_SANITIZERS "Enable ASan + UBSan on supported compilers" OFF)

find_package(Threads REQUIRED)
find_library(LUME_SCRCPY_MATH_LIB m)

set(LUME_SCRCPY_WARNINGS -Wall -Wextra -Werror -Wpedantic)
if(LUME_SCRCPY_ENABLE_SANITIZERS)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

add_library(lume_scrcpy STATIC
    src/adb_client.c
    src/scrcpy_stream.c
    src/lau1_bridge.c
    src/lau1_gop_queue.c
    src/uhid_control.c
    src/adapter.c
)
target_include_directories(lume_scrcpy
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(lume_scrcpy PUBLIC Threads::Threads)
if(LUME_SCRCPY_MATH_LIB)
    target_link_libraries(lume_scrcpy PUBLIC ${LUME_SCRCPY_MATH_LIB})
endif()
target_compile_options(lume_scrcpy PRIVATE ${LUME_SCRCPY_WARNINGS})

add_executable(lume-scrcpy src/main.c)
target_include_directories(lume-scrcpy PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(lume-scrcpy PRIVATE lume_scrcpy)
target_compile_options(lume-scrcpy PRIVATE ${LUME_SCRCPY_WARNINGS})

if(ANDROID)
    set_target_properties(lume_scrcpy PROPERTIES POSITION_INDEPENDENT_CODE ON)
    set_target_properties(lume-scrcpy PROPERTIES POSITION_INDEPENDENT_CODE ON)
    target_compile_options(lume-scrcpy PRIVATE -fPIE)
    target_link_options(lume-scrcpy PRIVATE -pie)
endif()

if(LUME_SCRCPY_BUILD_TESTS AND NOT ANDROID)
    enable_testing()

    add_executable(test_scrcpy_protocol tests/test_scrcpy_protocol.c)
    target_include_directories(test_scrcpy_protocol PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_scrcpy_protocol PRIVATE lume_scrcpy)
    target_compile_options(test_scrcpy_protocol PRIVATE ${LUME_SCRCPY_WARNINGS})
    add_test(NAME scrcpy_protocol COMMAND test_scrcpy_protocol)
    set_tests_properties(scrcpy_protocol PROPERTIES TIMEOUT 30)

    add_executable(test_uhid_control tests/test_uhid_control.c)
    target_include_directories(test_uhid_control PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_uhid_control PRIVATE lume_scrcpy)
    target_compile_options(test_uhid_control PRIVATE ${LUME_SCRCPY_WARNINGS})
    add_test(NAME uhid_control COMMAND test_uhid_control)
    set_tests_properties(uhid_control PROPERTIES TIMEOUT 30)

    add_executable(test_adb_loopback tests/test_adb_loopback.c)
    target_include_directories(test_adb_loopback PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_adb_loopback PRIVATE lume_scrcpy Threads::Threads)
    target_compile_options(test_adb_loopback PRIVATE ${LUME_SCRCPY_WARNINGS})
    add_test(NAME adb_loopback COMMAND test_adb_loopback)
    set_tests_properties(adb_loopback PROPERTIES TIMEOUT 30)

    add_executable(test_e2e_loopback tests/test_e2e_loopback.c)
    target_include_directories(test_e2e_loopback PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_e2e_loopback PRIVATE lume_scrcpy Threads::Threads)
    target_compile_options(test_e2e_loopback PRIVATE ${LUME_SCRCPY_WARNINGS})
    add_test(NAME e2e_loopback COMMAND test_e2e_loopback)
    set_tests_properties(e2e_loopback PROPERTIES TIMEOUT 30)

    add_executable(test_gop_queue tests/test_gop_queue.c)
    target_include_directories(test_gop_queue PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(test_gop_queue PRIVATE lume_scrcpy Threads::Threads)
    target_compile_options(test_gop_queue PRIVATE ${LUME_SCRCPY_WARNINGS})
    add_test(NAME gop_queue COMMAND test_gop_queue)
    set_tests_properties(gop_queue PROPERTIES TIMEOUT 30)

    # Runs the real lume-scrcpy binary against loopback mocks of adb, scrcpy-server and LAU1.
    add_executable(test_idle_reclaim tests/test_idle_reclaim.c)
    target_include_directories(test_idle_reclaim PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(test_idle_reclaim PRIVATE
        LUME_SCRCPY_BIN="$<TARGET_FILE:lume-scrcpy>")
    target_link_libraries(test_idle_reclaim PRIVATE lume_scrcpy)
    target_compile_options(test_idle_reclaim PRIVATE ${LUME_SCRCPY_WARNINGS})
    add_dependencies(test_idle_reclaim lume-scrcpy)
    add_test(NAME idle_reclaim COMMAND test_idle_reclaim)
    set_tests_properties(idle_reclaim PROPERTIES TIMEOUT 30)

    add_executable(test_contract6_lifecycle tests/test_contract6_lifecycle.c)
    target_include_directories(test_contract6_lifecycle PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_compile_definitions(test_contract6_lifecycle PRIVATE
        LUME_SCRCPY_MANIFEST_PATH="${CMAKE_CURRENT_SOURCE_DIR}/adapter-manifest.json")
    target_link_libraries(test_contract6_lifecycle PRIVATE lume_scrcpy)
    target_compile_options(test_contract6_lifecycle PRIVATE ${LUME_SCRCPY_WARNINGS})
    add_test(NAME contract6_lifecycle COMMAND test_contract6_lifecycle)
    set_tests_properties(contract6_lifecycle PROPERTIES TIMEOUT 30)
endif()
