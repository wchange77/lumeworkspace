# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(lume_adapter_sandbox LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(LUME_SANDBOX_BUILD_TESTS "Build box/sandbox unit and security tests" ON)
option(LUME_SANDBOX_ENABLE_SANITIZERS "Enable ASan + UBSan on supported compilers" OFF)

set(LUME_SANDBOX_WARNINGS -Wall -Wextra -Werror -Wpedantic)
if(LUME_SANDBOX_ENABLE_SANITIZERS)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

get_filename_component(LUME_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)

add_library(lume_adapter_sandbox STATIC
    src/lume_adapter_sandbox.c
)
target_include_directories(lume_adapter_sandbox
    PUBLIC
        $<BUILD_INTERFACE:${LUME_REPO_ROOT}/box/include>
)
target_compile_options(lume_adapter_sandbox PRIVATE ${LUME_SANDBOX_WARNINGS})

add_executable(lume-sandbox-exec
    src/lume_sandbox_exec.c
)
target_link_libraries(lume-sandbox-exec PRIVATE lume_adapter_sandbox)
target_compile_options(lume-sandbox-exec PRIVATE ${LUME_SANDBOX_WARNINGS})

if(LUME_SANDBOX_BUILD_TESTS AND NOT ANDROID)
    find_package(Threads REQUIRED)
    enable_testing()

    add_executable(test_sandbox_security
        tests/test_sandbox_security.c
    )
    target_link_libraries(test_sandbox_security PRIVATE lume_adapter_sandbox Threads::Threads)
    target_compile_options(test_sandbox_security PRIVATE ${LUME_SANDBOX_WARNINGS})
    target_compile_definitions(test_sandbox_security PRIVATE
        LUME_SANDBOX_EXEC_BIN="$<TARGET_FILE:lume-sandbox-exec>"
    )
    add_test(NAME sandbox_security COMMAND test_sandbox_security)
    set_tests_properties(sandbox_security PROPERTIES TIMEOUT 60)
endif()
