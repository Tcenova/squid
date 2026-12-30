# SQUID: raw-parallel e-paper scan driver.
#
# Two ways to build:
#   - ESP-IDF component: when ESP_PLATFORM is defined (idf.py / PlatformIO).
#     Builds the portable core plus the display object, the scan backend and
#     the power chip driver.
#   - Host build (Linux / macOS): the portable core, the simulator, unit tests
#     and the host_sim example.
#       cmake -S . -B build -G Ninja && cmake --build build && ctest --test-dir build
#
# SPDX-License-Identifier: MIT

set(SQUID_CORE_SOURCES
    src/core/waveform.c
    src/core/pixels.c
    src/core/render_fast.c
    src/core/simd.c
    src/core/plan.c
    src/core/engine.c
    src/core/timing.c
    src/core/panels.c
    src/core/vcom.c
)

# One folder per chip; each file is empty on the other chips.
set(SQUID_SIMD_SOURCES
    src/arch/esp32s3/build_transitions_s3.S
    src/arch/esp32s3/render_transitions_s3.S
    src/arch/esp32s31/build_transitions_s31.S
    src/arch/esp32s31/render_transitions_s31.S
)

set(SQUID_WAVEFORM_SOURCES
    src/waveforms/metalio_tables.c
    third_party/metalio_waveforms/src/my_waveform.c
    third_party/metalio_waveforms/src/my_waveform_trim.c
)

# epdiy's tables (LGPL-3.0): host tests and tools only. An application that
# wants them compiles this file itself.
set(SQUID_HOST_WAVEFORM_SOURCES src/waveforms/epdiy_tables.c)

set(SQUID_PUBLIC_INCLUDE_DIRS
    include
    third_party/epdiy_types/include  # the waveform data types, at the path the vendored files use
)

# ESP-IDF only: the display object, the power chip drivers, and the code for the
# ESP32's own hardware (scan backend, DMA row copier).
set(SQUID_DEVICE_SOURCES
    src/display.c
    src/power/tps65185.c
    src/power/tps65185_i2c.c
    src/power/tps65185_power.c
    src/esp32/scan_lcd.c
    src/esp32/scan_feed_direct.c
    src/esp32/scan_feed_bounce.c
    src/esp32/dma_copier.c
    src/esp32/timer_task.c
)

if(ESP_PLATFORM)
    idf_component_register(
        SRCS ${SQUID_CORE_SOURCES} ${SQUID_SIMD_SOURCES} ${SQUID_WAVEFORM_SOURCES} ${SQUID_DEVICE_SOURCES}
        INCLUDE_DIRS ${SQUID_PUBLIC_INCLUDE_DIRS}
        # squid_tps65185_i2c.h includes driver/i2c_master.h.
        REQUIRES esp_driver_i2c
        PRIV_REQUIRES heap log esp_driver_gpio esp_driver_mcpwm esp_driver_dma esp_hal_lcd esp_hal_i2s
                      esp_mm esp_timer esp_hw_support esp_rom
    )
    return()
endif()

cmake_minimum_required(VERSION 3.16)
project(squid C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Our own code is held to a strict warning level; the vendored waveform files
# are built as they are, with default warnings.
set(SQUID_STRICT_WARNINGS -Wall -Wextra -Wshadow -Wconversion -Wno-sign-conversion
                            -Wstrict-prototypes -Wmissing-prototypes)

add_library(squid_waveforms STATIC ${SQUID_WAVEFORM_SOURCES} ${SQUID_HOST_WAVEFORM_SOURCES})
target_include_directories(squid_waveforms
    PUBLIC ${SQUID_PUBLIC_INCLUDE_DIRS}
    PRIVATE src/waveforms/host_stubs  # esp_log.h, esp_heap_caps.h for the host
)

add_library(squid STATIC ${SQUID_CORE_SOURCES})
target_include_directories(squid PUBLIC ${SQUID_PUBLIC_INCLUDE_DIRS})
target_compile_options(squid PRIVATE ${SQUID_STRICT_WARNINGS})

# Absolute paths, for targets defined in subdirectories (test/).
list(TRANSFORM SQUID_CORE_SOURCES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/"
     OUTPUT_VARIABLE SQUID_CORE_SOURCES_ABSOLUTE)
list(TRANSFORM SQUID_PUBLIC_INCLUDE_DIRS PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/"
     OUTPUT_VARIABLE SQUID_PUBLIC_INCLUDE_DIRS_ABSOLUTE)
# Internal headers (kernels.h, plan.h), for the tests, benchmarks and tools
# that use the kernels and the planner directly. Not for applications.
set(SQUID_INTERNAL_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/core")
set(SQUID_SIM_SOURCES src/sim/panel_sim.c src/sim/png.c src/sim/vcd.c)
list(TRANSFORM SQUID_SIM_SOURCES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/"
     OUTPUT_VARIABLE SQUID_SIM_SOURCES_ABSOLUTE)

add_library(squid_sim STATIC ${SQUID_SIM_SOURCES})
target_link_libraries(squid_sim PUBLIC squid)
target_compile_options(squid_sim PRIVATE ${SQUID_STRICT_WARNINGS})

enable_testing()
add_subdirectory(test)
add_subdirectory(examples/host_sim)
add_subdirectory(benchmarks/host_render)

# Waveform analysis tool (host only).
add_executable(waveform_report tools/waveform_report.c)
target_link_libraries(waveform_report PRIVATE squid squid_waveforms)

# The data behind the figures in docs/figures, from SQUID's own timing,
# waveforms and engine (host only). tools/doc_figures.py draws them:
#   ./build/doc_data docs/figures/figure_data.json && python3 tools/doc_figures.py
add_executable(doc_data tools/doc_data.c)
target_link_libraries(doc_data PRIVATE squid squid_waveforms)
target_include_directories(doc_data PRIVATE ${SQUID_INTERNAL_INCLUDE_DIR})
target_compile_options(doc_data PRIVATE ${SQUID_STRICT_WARNINGS})
