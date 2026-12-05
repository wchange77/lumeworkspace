# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(lume_direct_capture C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

find_package(Threads REQUIRED)

set(LUME_DIRECT_SOURCES
    src/lume_direct_capture.c
    src/lume_direct_window.c
    src/lume_direct_portal_linux.c
    src/lume_direct_imu.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../rtc/src/frame_pool.c
)

if(APPLE)
    list(APPEND LUME_DIRECT_SOURCES src/lume_direct_iosurface.c)
endif()

add_library(lume_direct_capture STATIC ${LUME_DIRECT_SOURCES})
target_include_directories(lume_direct_capture
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/../rtc/include
)
target_compile_options(lume_direct_capture PRIVATE -Wall -Wextra -Werror -Wpedantic)
target_link_libraries(lume_direct_capture PUBLIC Threads::Threads)

if(UNIX AND NOT APPLE)
    target_link_libraries(lume_direct_capture PUBLIC m ${CMAKE_DL_LIBS})
elseif(APPLE)
    target_link_libraries(lume_direct_capture PUBLIC
        "-framework IOSurface"
        "-framework CoreFoundation"
    )
endif()

include(CTest)
if(BUILD_TESTING)
    add_executable(test_direct_capture tests/test_direct_capture.c)
    target_link_libraries(test_direct_capture PRIVATE lume_direct_capture)
    target_compile_options(test_direct_capture PRIVATE -Wall -Wextra -Werror -Wpedantic)
    add_test(NAME direct_capture COMMAND test_direct_capture)

    add_executable(test_direct_window_portal tests/test_direct_window_portal.c)
    target_link_libraries(test_direct_window_portal PRIVATE lume_direct_capture)
    target_compile_options(test_direct_window_portal PRIVATE -Wall -Wextra -Werror -Wpedantic)
    add_test(NAME direct_window_portal COMMAND test_direct_window_portal)

    add_executable(test_direct_imu tests/test_direct_imu.c)
    target_link_libraries(test_direct_imu PRIVATE lume_direct_capture)
    target_compile_options(test_direct_imu PRIVATE -Wall -Wextra -Werror -Wpedantic)
    add_test(NAME direct_imu COMMAND test_direct_imu)
endif()
