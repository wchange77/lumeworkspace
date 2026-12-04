# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(lume_abi_interop LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

set(REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../..")

add_library(lume_interop_core STATIC
    ${REPO_ROOT}/rtc/src/frame_pool.c
    ${REPO_ROOT}/rtc/src/annexb.c
    ${REPO_ROOT}/rtc/src/tile_qos.c
    ${REPO_ROOT}/rtc/src/tile_fence.c
    ${REPO_ROOT}/rtc/src/gop_shadow.c
    ${REPO_ROOT}/rtc/src/au_wire.c
    ${REPO_ROOT}/rtc/src/au_receiver.c
    ${REPO_ROOT}/rtc/src/tile_scheduler.c
    ${REPO_ROOT}/rtc/src/decode_ingress.c
    ${REPO_ROOT}/rtc/src/backend_mediacodec.c
    ${REPO_ROOT}/rtc/src/rtc_android.c
    ${REPO_ROOT}/rtc/tests/fake_ndk/fake_ndk.c
    ${REPO_ROOT}/direct/src/lume_direct_capture.c
)
target_compile_definitions(lume_interop_core PRIVATE LUME_HAVE_MEDIACODEC=1)
target_include_directories(lume_interop_core BEFORE PRIVATE
    ${REPO_ROOT}/rtc/tests/fake_ndk/include
    ${REPO_ROOT}/rtc/tests/fake_ndk
    ${REPO_ROOT}/rtc/src
)
target_include_directories(lume_interop_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${REPO_ROOT}/rtc/include
    ${REPO_ROOT}/box/include
    ${REPO_ROOT}/box/audio/include
    ${REPO_ROOT}/direct/include
    ${REPO_ROOT}/mobile/bridge/include
    ${REPO_ROOT}/hw/esp-hid/include
)
target_link_libraries(lume_interop_core PUBLIC Threads::Threads)
target_compile_options(lume_interop_core PRIVATE -Wall -Wextra -Werror -Wpedantic)

include(CTest)
if(BUILD_TESTING)
    add_executable(test_abi_interop test_abi_interop.c)
    target_include_directories(test_abi_interop PRIVATE ${REPO_ROOT}/rtc/tests/fake_ndk)
    target_link_libraries(test_abi_interop PRIVATE lume_interop_core)
    target_compile_options(test_abi_interop PRIVATE -Wall -Wextra -Werror -Wpedantic)
    add_test(NAME abi_interop_c11 COMMAND test_abi_interop)

    add_executable(test_abi_interop_cpp test_abi_interop_cpp.cpp)
    target_link_libraries(test_abi_interop_cpp PRIVATE lume_interop_core)
    target_compile_options(test_abi_interop_cpp PRIVATE -Wall -Wextra -Werror)
    add_test(NAME abi_interop_cpp17 COMMAND test_abi_interop_cpp)
endif()
