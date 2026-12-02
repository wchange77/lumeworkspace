# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(lume_esp_hid C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_library(lume_ehid STATIC
    src/lume_ehid_frame.c
    src/lume_ehid_hid.c
    src/lume_ehid_bridge.c
)
target_include_directories(lume_ehid PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(lume_ehid PRIVATE -Wall -Wextra -Werror -Wpedantic)

if(UNIX)
    add_executable(lume-ehid-sim tools/lume_ehid_sim.c)
    target_link_libraries(lume-ehid-sim PRIVATE lume_ehid Threads::Threads m)
    target_compile_options(lume-ehid-sim PRIVATE -Wall -Wextra -Werror -Wpedantic)
endif()

include(CTest)
if(BUILD_TESTING)
    add_executable(test_ehid_bridge tests/test_ehid_bridge.c)
    target_link_libraries(test_ehid_bridge PRIVATE lume_ehid m)
    target_compile_options(test_ehid_bridge PRIVATE -Wall -Wextra -Werror -Wpedantic)
    add_test(NAME ehid_bridge COMMAND test_ehid_bridge)

    if(UNIX)
        add_test(NAME ehid_pty_sim COMMAND lume-ehid-sim --self-test)
    endif()
endif()
