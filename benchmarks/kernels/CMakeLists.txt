# On-target kernel check and benchmark for squid.
#   . ~/esp/esp-idf-v6.1/export.sh
#   idf.py -C benchmarks/kernels set-target esp32s31 build   (or esp32s3: builds, never run)
# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)
# The repository root is the squid component.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../..")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(squid_kernel_bench)
