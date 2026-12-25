# Panel-power-off bring-up of the scan backend on the Metalio E-Ink4-Plus.
# Never powers the panel; see main/scan_bringup_main.c.
#   . ~/esp/esp-idf/export.sh
#   idf.py -C examples/scan_bringup set-target esp32s31 build
# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)
# The repository root is the SQUID component.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../.." "${CMAKE_CURRENT_LIST_DIR}/../common/metalio_plus")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(squid_scan_bringup)
