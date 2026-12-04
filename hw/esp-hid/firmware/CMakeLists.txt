# SPDX-License-Identifier: GPL-3.0-only
cmake_minimum_required(VERSION 3.16)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# Trim the build to main and its direct dependencies (TinyUSB, timer, UART).
idf_build_set_property(MINIMAL_BUILD ON)
project(lume_esp_hid_fw)
