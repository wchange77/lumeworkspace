# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)
project(lume_remote_experimental LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)

# D4 Mandatory Tier 2 Feature Gates: strictly OFF by default.
option(LUME_ENABLE_EXPERIMENTAL_REMOTE
    "Enable Tier 2 experimental remote plugin points (FreeRDP/VNC/Deskflow)" OFF)
option(LUME_ENABLE_FREERDP
    "Enable experimental FreeRDP external-process launch policy" OFF)
option(LUME_ENABLE_LIBVNCSERVER
    "Enable experimental libvncserver/RFB external-process launch policy" OFF)
option(LUME_ENABLE_DESKFLOW
    "Enable experimental Deskflow external-process launch policy (GPL-2.0-only process-isolated)" OFF)
option(LUME_REMOTE_BUILD_TESTS
    "Build box/remote unit and smoke tests" ON)
option(LUME_REMOTE_ENABLE_SANITIZERS
    "Enable ASan + UBSan on supported compilers" OFF)

if(NOT LUME_ENABLE_EXPERIMENTAL_REMOTE)
    message(STATUS
        "lume-remote-experimental: DISABLED (LUME_ENABLE_EXPERIMENTAL_REMOTE=OFF) — Tier 2 optional "
        "experimental remote plugins (FreeRDP/VNC/Deskflow) isolated; excluded from default RK3566 APK "
        "and non-blocking for v1.0 release. Building zero targets.")
    return()
endif()

message(STATUS
    "lume-remote-experimental: ENABLED (LUME_ENABLE_EXPERIMENTAL_REMOTE=ON) — building separate-process "
    "orchestration boundary ONLY (zero linkage to freerdp, libvncserver, or GPL-2.0-only deskflow). "
    "Sub-gates: FREERDP=${LUME_ENABLE_FREERDP}, LIBVNCSERVER=${LUME_ENABLE_LIBVNCSERVER}, DESKFLOW=${LUME_ENABLE_DESKFLOW}")

find_package(Threads REQUIRED)

set(LUME_REMOTE_WARNINGS -Wall -Wextra -Werror -Wpedantic)
if(LUME_REMOTE_ENABLE_SANITIZERS)
    add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

get_filename_component(LUME_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)

# Strictly pure C11 process-boundary orchestration + LumeWorkspace's dual-fence guard.
# NEVER statically or dynamically links freerdp, libvncserver, or GPL-2.0-only deskflow.
add_library(lume_remote_experimental STATIC
    src/remote_manifest.c
    src/remote_plugin.c
    ${LUME_REPO_ROOT}/rtc/src/tile_fence.c
)
target_include_directories(lume_remote_experimental
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<BUILD_INTERFACE:${LUME_REPO_ROOT}/rtc/include>
)
target_compile_definitions(lume_remote_experimental PUBLIC
    LUME_REMOTE_FREERDP_OPT_IN=$<BOOL:${LUME_ENABLE_FREERDP}>
    LUME_REMOTE_VNC_OPT_IN=$<BOOL:${LUME_ENABLE_LIBVNCSERVER}>
    LUME_REMOTE_DESKFLOW_OPT_IN=$<BOOL:${LUME_ENABLE_DESKFLOW}>
)
target_link_libraries(lume_remote_experimental PUBLIC Threads::Threads)
target_compile_options(lume_remote_experimental PRIVATE ${LUME_REMOTE_WARNINGS})

add_executable(lume-remote-experimental src/main.c)
target_compile_definitions(lume-remote-experimental PRIVATE
    LUME_REMOTE_MANIFEST_DIR="${CMAKE_CURRENT_SOURCE_DIR}/manifests"
)
target_link_libraries(lume-remote-experimental PRIVATE lume_remote_experimental)
target_compile_options(lume-remote-experimental PRIVATE ${LUME_REMOTE_WARNINGS})

if(LUME_REMOTE_BUILD_TESTS AND NOT ANDROID)
    enable_testing()

    add_executable(test_remote_manifests_and_isolation
        tests/test_remote_manifests_and_isolation.c
    )
    target_compile_definitions(test_remote_manifests_and_isolation PRIVATE
        LUME_REMOTE_MANIFEST_DIR="${CMAKE_CURRENT_SOURCE_DIR}/manifests"
        LUME_REMOTE_CMAKELISTS_PATH="${CMAKE_CURRENT_SOURCE_DIR}/CMakeLists.txt"
    )
    target_link_libraries(test_remote_manifests_and_isolation PRIVATE lume_remote_experimental)
    target_compile_options(test_remote_manifests_and_isolation PRIVATE ${LUME_REMOTE_WARNINGS})
    add_test(NAME remote_manifests_and_isolation COMMAND test_remote_manifests_and_isolation)
    set_tests_properties(remote_manifests_and_isolation PROPERTIES TIMEOUT 30)

    add_executable(test_remote_evict_and_fence
        tests/test_remote_evict_and_fence.c
    )
    target_link_libraries(test_remote_evict_and_fence PRIVATE lume_remote_experimental)
    target_compile_options(test_remote_evict_and_fence PRIVATE ${LUME_REMOTE_WARNINGS})
    add_test(NAME remote_evict_and_fence COMMAND test_remote_evict_and_fence)
    set_tests_properties(remote_evict_and_fence PROPERTIES TIMEOUT 30)
endif()
