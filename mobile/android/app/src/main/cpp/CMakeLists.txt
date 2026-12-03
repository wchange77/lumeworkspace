# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.22)
project(lume_mobile_jni LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

set(LUME_BRIDGE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../../../../../bridge")
if(NOT EXISTS "${LUME_BRIDGE_DIR}/src/lume_mobile_touch.c")
    message(FATAL_ERROR "Cannot locate mobile/bridge/src/lume_mobile_touch.c at ${LUME_BRIDGE_DIR}")
endif()

set(LUME_JNI_WARNINGS -Wall -Wextra -Werror -Wpedantic)

if(ANDROID)
    add_library(lume_mobile_jni SHARED
        "${LUME_BRIDGE_DIR}/src/lume_mobile_touch.c"
        "${CMAKE_CURRENT_SOURCE_DIR}/lume_mobile_jni.c"
    )
    target_include_directories(lume_mobile_jni PRIVATE
        "${LUME_BRIDGE_DIR}/include"
    )
    target_compile_options(lume_mobile_jni PRIVATE
        ${LUME_JNI_WARNINGS}
        -fvisibility=hidden
    )
    # Public NDK libraries only (libm + libc via C runtime); enforce 16 KB page alignment
    # across NDK r26..r28+ and restrict dynamic exports to JNI entry points.
    target_link_libraries(lume_mobile_jni PRIVATE m)
    target_link_options(lume_mobile_jni PRIVATE
        -Wl,--no-undefined
        -Wl,-z,max-page-size=16384
        -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/liblume_mobile_jni.map
    )
    set_property(TARGET lume_mobile_jni APPEND PROPERTY LINK_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/liblume_mobile_jni.map"
    )
else()
    option(LUME_MOBILE_JNI_BUILD_TESTS "Build host C11 JNI unit tests" ON)
    find_package(Threads REQUIRED)
    if(LUME_MOBILE_JNI_BUILD_TESTS)
        enable_testing()
        find_package(JNI REQUIRED)
        add_executable(test_mobile_jni
            "${LUME_BRIDGE_DIR}/src/lume_mobile_touch.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/lume_mobile_jni.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_mobile_jni.c"
        )
        target_include_directories(test_mobile_jni PRIVATE
            "${LUME_BRIDGE_DIR}/include"
        )
        target_include_directories(test_mobile_jni SYSTEM PRIVATE
            ${JAVA_INCLUDE_PATH}
            ${JAVA_INCLUDE_PATH2}
        )
        target_compile_options(test_mobile_jni PRIVATE ${LUME_JNI_WARNINGS})
        target_link_libraries(test_mobile_jni PRIVATE Threads::Threads m)
        add_test(NAME mobile_jni COMMAND test_mobile_jni)

        # Also build a host-loadable JNI shared library so JVM unit tests can exercise
        # real JNI linkage against org.lumeworkspace.cast.MobileTouchBridge when configured.
        add_library(lume_mobile_jni_host SHARED
            "${LUME_BRIDGE_DIR}/src/lume_mobile_touch.c"
            "${CMAKE_CURRENT_SOURCE_DIR}/lume_mobile_jni.c"
        )
        set_target_properties(lume_mobile_jni_host PROPERTIES OUTPUT_NAME lume_mobile_jni)
        target_include_directories(lume_mobile_jni_host PRIVATE "${LUME_BRIDGE_DIR}/include")
        target_include_directories(lume_mobile_jni_host SYSTEM PRIVATE
            ${JAVA_INCLUDE_PATH}
            ${JAVA_INCLUDE_PATH2}
        )
        target_compile_options(lume_mobile_jni_host PRIVATE ${LUME_JNI_WARNINGS})
        target_link_libraries(lume_mobile_jni_host PRIVATE Threads::Threads m)
    endif()
endif()
