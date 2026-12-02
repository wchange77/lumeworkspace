# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(lume_mobile_bridge C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

add_library(lume_mobile_touch STATIC
    src/lume_mobile_touch.c
)
target_include_directories(lume_mobile_touch PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_options(lume_mobile_touch PRIVATE -Wall -Wextra -Werror -Wpedantic)

include(CTest)
if(BUILD_TESTING)
    add_executable(test_mobile_touch tests/test_mobile_touch.c)
    target_link_libraries(test_mobile_touch PRIVATE lume_mobile_touch m)
    target_compile_options(test_mobile_touch PRIVATE -Wall -Wextra -Werror -Wpedantic)
    add_test(NAME mobile_touch COMMAND test_mobile_touch)
endif()
