# The display object on a real panel: a full image, then quick updates.
#   . ~/esp/esp-idf/export.sh
#   idf.py -C examples/display set-target esp32s31 build
# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../.." "${CMAKE_CURRENT_LIST_DIR}/../common/metalio_plus")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(squid_display_example)
