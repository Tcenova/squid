# squid: raw-parallel e-paper scan driver.
#
# Two ways to build:
#   - ESP-IDF component: when ESP_PLATFORM is defined (idf.py / PlatformIO).
#     Builds the portable core plus src/esp (scan backend, boards).
#   - Host build (Linux / macOS): the portable core, the simulator, unit tests
#     and the host_sim example.
#       cmake -S . -B build -G Ninja && cmake --build build && ctest --test-dir build
#
# SPDX-License-Identifier: MIT

set(SQUID_CORE_SOURCES
    src/core/waveform.c
    src/core/pixels.c
    src/core/render_fast.c
    src/core/render_vector.c
    src/core/analysis_vector.c
    src/core/plan.c
    src/core/engine.c
    src/core/timing.c
    src/core/panels.c
    src/core/vcom.c
)

set(SQUID_WAVEFORM_SOURCES
    third_party/epdiy_waveforms/builtin_tables.c
    third_party/epdiy_waveforms/epdiy_glue.c
    third_party/metalio_waveforms/metalio_glue.c
    third_party/metalio_waveforms/src/my_waveform.c
    third_party/metalio_waveforms/src/my_waveform_trim.c
)

set(SQUID_PUBLIC_INCLUDE_DIRS
    include
    third_party/epdiy_waveforms/include
    third_party/metalio_waveforms/include
)
# The glue files include the vendored files as "src/...".
set(SQUID_PRIVATE_INCLUDE_DIRS
    third_party/epdiy_waveforms
    third_party/metalio_waveforms
)

# ESP-IDF only: the scan backend (LCD_CAM, GDMA, MCPWM), the TPS65185 power
# chip, board definitions and the DMA row copier.
set(SQUID_ESP_SOURCES
    src/esp/scan_lcd.c
    src/esp/tps65185.c
    src/esp/tps65185_power.c
    src/esp/board_metalio_plus.c
    src/esp/dma_copier.c
)

if(ESP_PLATFORM)
    idf_component_register(
        SRCS ${SQUID_CORE_SOURCES} ${SQUID_WAVEFORM_SOURCES} ${SQUID_ESP_SOURCES}
        INCLUDE_DIRS ${SQUID_PUBLIC_INCLUDE_DIRS}
        PRIV_INCLUDE_DIRS ${SQUID_PRIVATE_INCLUDE_DIRS}
        # Public headers include driver/i2c_master.h (board, power chip).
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

add_library(squid_waveforms STATIC ${SQUID_WAVEFORM_SOURCES})
target_include_directories(squid_waveforms
    PUBLIC ${SQUID_PUBLIC_INCLUDE_DIRS}
    PRIVATE ${SQUID_PRIVATE_INCLUDE_DIRS}
            third_party/metalio_waveforms/host_stubs  # esp_log.h, esp_heap_caps.h for the host
)

add_library(squid STATIC ${SQUID_CORE_SOURCES})
target_include_directories(squid PUBLIC ${SQUID_PUBLIC_INCLUDE_DIRS})
target_compile_options(squid PRIVATE ${SQUID_STRICT_WARNINGS})

# Absolute paths, for targets defined in subdirectories (test/).
list(TRANSFORM SQUID_CORE_SOURCES PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/"
     OUTPUT_VARIABLE SQUID_CORE_SOURCES_ABSOLUTE)
list(TRANSFORM SQUID_PUBLIC_INCLUDE_DIRS PREPEND "${CMAKE_CURRENT_SOURCE_DIR}/"
     OUTPUT_VARIABLE SQUID_PUBLIC_INCLUDE_DIRS_ABSOLUTE)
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
target_include_directories(waveform_report PRIVATE third_party/epdiy_waveforms/include
                                                   third_party/metalio_waveforms/include
                                                   third_party/metalio_waveforms)

# The data behind the figures in docs/figures, from squid's own timing,
# waveforms and engine (host only). tools/doc_figures.py draws them:
#   ./build/doc_data docs/figures/figure_data.json && python3 tools/doc_figures.py
add_executable(doc_data tools/doc_data.c)
target_link_libraries(doc_data PRIVATE squid squid_waveforms)
target_include_directories(doc_data PRIVATE third_party/metalio_waveforms/include)
target_compile_options(doc_data PRIVATE ${SQUID_STRICT_WARNINGS})
