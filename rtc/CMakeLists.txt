# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(lume_rtc LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(LUME_RTC_BUILD_TESTS "Build rtc/ unit tests" ON)
option(LUME_RTC_ENABLE_SANITIZERS "Enable ASan + UBSan on supported compilers" OFF)

find_package(Threads REQUIRED)

add_library(lume_frame_ingress STATIC
    src/frame_pool.c
)
target_include_directories(lume_frame_ingress
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
)
target_link_libraries(lume_frame_ingress
    PUBLIC
        Threads::Threads
)
target_compile_options(lume_frame_ingress PRIVATE
    -Wall -Wextra -Werror -Wpedantic
)

if(LUME_RTC_ENABLE_SANITIZERS)
    target_compile_options(lume_frame_ingress PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(lume_frame_ingress PUBLIC -fsanitize=address,undefined)
endif()

if(LUME_RTC_BUILD_TESTS)
    enable_testing()
    add_executable(test_frame_pool
        tests/test_frame_pool.c
    )
    target_link_libraries(test_frame_pool PRIVATE lume_frame_ingress)
    target_compile_options(test_frame_pool PRIVATE
        -Wall -Wextra -Werror -Wpedantic
    )
    add_test(NAME frame_pool COMMAND test_frame_pool)
endif()
