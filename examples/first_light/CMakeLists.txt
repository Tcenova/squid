# First panel-powered test on the Metalio E-Ink4-Plus: clear to white, then an
# alignment pattern. Waits for a 'g' on the USB console before powering up.
#   . ~/esp/esp-idf-v6.1/export.sh
#   idf.py -C examples/first_light set-target esp32s31 build
# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../..")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(squid_first_light)
