# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(lume_audio LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

option(LUME_AUDIO_BUILD_TESTS "Build box/audio unit, DSP, concurrency, and backend tests" ON)
option(LUME_AUDIO_ENABLE_SANITIZERS "Enable ASan + UBSan on supported compilers" OFF)

find_package(Threads REQUIRED)

set(LUME_AUDIO_WARNINGS -Wall -Wextra -Werror -Wpedantic)
if(LUME_AUDIO_ENABLE_SANITIZERS)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

set(LUME_AUDIO_MATH_LIB "")
if(NOT APPLE AND NOT WIN32)
    set(LUME_AUDIO_MATH_LIB m)
endif()

set(LUME_AUDIO_CORE_SOURCES
    src/ring_buffer.c
    src/audio_bus.c
    src/audio_route_json.c
    src/laf1_ingress.c
)

set(LUME_AUDIO_BACKEND_SOURCES
    src/backend_aaudio.c
    src/backend_pipewire.c
    src/backend_alsa.c
    src/backend_null.c
    src/backend_select.c
)

add_library(lume_audio STATIC
    ${LUME_AUDIO_CORE_SOURCES}
    ${LUME_AUDIO_BACKEND_SOURCES}
)
set_target_properties(lume_audio PROPERTIES
    OUTPUT_NAME lumeaudio
    POSITION_INDEPENDENT_CODE ON
)
target_include_directories(lume_audio
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(lume_audio
    PUBLIC Threads::Threads
    PRIVATE ${CMAKE_DL_LIBS} ${LUME_AUDIO_MATH_LIB}
)
if(ANDROID)
    target_link_libraries(lume_audio PUBLIC aaudio)
endif()
target_compile_options(lume_audio PRIVATE ${LUME_AUDIO_WARNINGS})

if(LUME_AUDIO_BUILD_TESTS)
    enable_testing()

    add_executable(test_audio_dsp tests/test_audio_dsp.c)
    target_link_libraries(test_audio_dsp PRIVATE lume_audio ${LUME_AUDIO_MATH_LIB})
    target_compile_options(test_audio_dsp PRIVATE ${LUME_AUDIO_WARNINGS})
    add_test(NAME audio_dsp COMMAND test_audio_dsp)
    set_tests_properties(audio_dsp PROPERTIES TIMEOUT 60)

    add_executable(test_audio_route tests/test_audio_route.c)
    target_link_libraries(test_audio_route PRIVATE lume_audio ${LUME_AUDIO_MATH_LIB})
    target_compile_options(test_audio_route PRIVATE ${LUME_AUDIO_WARNINGS})
    add_test(NAME audio_route COMMAND test_audio_route)
    set_tests_properties(audio_route PROPERTIES TIMEOUT 60)

    add_executable(test_audio_avsync tests/test_audio_avsync.c)
    target_link_libraries(test_audio_avsync PRIVATE lume_audio ${LUME_AUDIO_MATH_LIB})
    target_compile_options(test_audio_avsync PRIVATE ${LUME_AUDIO_WARNINGS})
    add_test(NAME audio_avsync COMMAND test_audio_avsync)
    set_tests_properties(audio_avsync PROPERTIES TIMEOUT 60)

    add_executable(test_audio_concurrency tests/test_audio_concurrency.c)
    target_link_libraries(test_audio_concurrency PRIVATE lume_audio Threads::Threads ${LUME_AUDIO_MATH_LIB})
    target_compile_options(test_audio_concurrency PRIVATE ${LUME_AUDIO_WARNINGS})
    add_test(NAME audio_concurrency COMMAND test_audio_concurrency)
    set_tests_properties(audio_concurrency PROPERTIES TIMEOUT 60)

    add_executable(test_audio_laf1_ingress tests/test_audio_laf1_ingress.c)
    target_link_libraries(test_audio_laf1_ingress PRIVATE lume_audio ${LUME_AUDIO_MATH_LIB})
    target_compile_options(test_audio_laf1_ingress PRIVATE ${LUME_AUDIO_WARNINGS})
    add_test(NAME audio_laf1_ingress COMMAND test_audio_laf1_ingress)
    set_tests_properties(audio_laf1_ingress PROPERTIES TIMEOUT 60)

    if(NOT ANDROID)
        # Host test target compiling real src/backend_aaudio.c against the fake AAudio harness
        # so Android AAudio lifecycle, callbacks, and disconnect recovery run under ASan/UBSan CI.
        add_library(lume_audio_fake_aaudio STATIC
            ${LUME_AUDIO_CORE_SOURCES}
            ${LUME_AUDIO_BACKEND_SOURCES}
            tests/fake_aaudio/fake_aaudio.c
        )
        target_include_directories(lume_audio_fake_aaudio BEFORE PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fake_aaudio/include
            ${CMAKE_CURRENT_SOURCE_DIR}/tests/fake_aaudio
            ${CMAKE_CURRENT_SOURCE_DIR}/include
        )
        target_include_directories(lume_audio_fake_aaudio PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
        target_compile_definitions(lume_audio_fake_aaudio PRIVATE LUME_AUDIO_FAKE_AAUDIO=1)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            target_compile_definitions(lume_audio_fake_aaudio PUBLIC _POSIX_C_SOURCE=200809L)
        endif()
        target_link_libraries(lume_audio_fake_aaudio
            PUBLIC Threads::Threads
            PRIVATE ${CMAKE_DL_LIBS} ${LUME_AUDIO_MATH_LIB}
        )
        target_compile_options(lume_audio_fake_aaudio PRIVATE ${LUME_AUDIO_WARNINGS})

        add_executable(test_audio_backends tests/test_audio_backends.c)
        target_link_libraries(test_audio_backends PRIVATE lume_audio_fake_aaudio ${LUME_AUDIO_MATH_LIB})
        target_compile_options(test_audio_backends PRIVATE ${LUME_AUDIO_WARNINGS})
        add_test(NAME audio_backends COMMAND test_audio_backends)
        set_tests_properties(audio_backends PROPERTIES TIMEOUT 60)
    endif()
endif()
