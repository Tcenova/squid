# SQUID host unit tests. Each test_*.c is its own executable and ctest entry.
# SPDX-License-Identifier: MIT

add_library(squid_test_support STATIC synthetic_waveforms.c)
target_link_libraries(squid_test_support PUBLIC squid squid_waveforms)

set(SQUID_TESTS
    test_waveform
    test_pixels
    test_plan
    test_engine
    test_timing
    test_sim_output
    test_vcom
    test_scan_feed
)

foreach(test_name IN LISTS SQUID_TESTS)
    add_executable(${test_name} ${test_name}.c)
    target_link_libraries(${test_name} PRIVATE squid_test_support squid_sim)
    target_include_directories(${test_name} PRIVATE ${SQUID_INTERNAL_INCLUDE_DIR})
    target_compile_options(${test_name} PRIVATE -Wall -Wextra -Wshadow)
    target_compile_definitions(${test_name} PRIVATE TEST_OUTPUT_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    add_test(NAME ${test_name} COMMAND ${test_name})
endforeach()

# The same kernel and engine tests with SIMD on: the engine then takes the
# vector path, and plain C stand-ins for the assembly check how it calls them.
add_library(squid_simd STATIC ${SQUID_CORE_SOURCES_ABSOLUTE} simd_stand_in.c)
target_include_directories(squid_simd PUBLIC ${SQUID_PUBLIC_INCLUDE_DIRS_ABSOLUTE}
                                      PRIVATE ${SQUID_INTERNAL_INCLUDE_DIR})
target_compile_definitions(squid_simd PRIVATE SQUID_USE_SIMD=1)
add_library(squid_sim_simd STATIC ${SQUID_SIM_SOURCES_ABSOLUTE})
target_link_libraries(squid_sim_simd PUBLIC squid_simd)

foreach(test_name IN ITEMS test_pixels test_engine)
    add_executable(${test_name}_simd ${test_name}.c synthetic_waveforms.c)
    target_link_libraries(${test_name}_simd PRIVATE squid_sim_simd squid_waveforms)
    target_include_directories(${test_name}_simd PRIVATE ${SQUID_INTERNAL_INCLUDE_DIR})
    target_compile_options(${test_name}_simd PRIVATE -Wall -Wextra -Wshadow)
    add_test(NAME ${test_name}_simd COMMAND ${test_name}_simd)
endforeach()

# The assembly kernels themselves, run in an interpreter.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_test(NAME simd_kernels COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/run_simd_kernels.py)

# The power chip module and the board behind its lines are ESP-IDF code; they
# are built here against small stubs and driven with simulated chips.
add_executable(test_tps65185_power test_tps65185_power.c
               ${CMAKE_CURRENT_SOURCE_DIR}/../src/power/tps65185.c
               ${CMAKE_CURRENT_SOURCE_DIR}/../src/power/tps65185_i2c.c
               ${CMAKE_CURRENT_SOURCE_DIR}/../src/power/tps65185_power.c
               ${CMAKE_CURRENT_SOURCE_DIR}/../src/esp32/timer_task.c
               ${CMAKE_CURRENT_SOURCE_DIR}/../examples/common/metalio_plus/squid_board_metalio_plus.c)
target_include_directories(test_tps65185_power PRIVATE esp_stubs ../examples/common/metalio_plus/include)
target_link_libraries(test_tps65185_power PRIVATE squid squid_waveforms m)
target_compile_options(test_tps65185_power PRIVATE -Wall -Wextra -Wshadow)
add_test(NAME test_tps65185_power COMMAND test_tps65185_power)

# The display object, with a simulated panel in place of the scan backend.
add_executable(test_display test_display.c
               ${CMAKE_CURRENT_SOURCE_DIR}/../src/display.c
               ${CMAKE_CURRENT_SOURCE_DIR}/../src/esp32/timer_task.c)
target_include_directories(test_display PRIVATE esp_stubs)
target_link_libraries(test_display PRIVATE squid_test_support squid_sim m)
target_compile_options(test_display PRIVATE -Wall -Wextra -Wshadow)
add_test(NAME test_display COMMAND test_display)
