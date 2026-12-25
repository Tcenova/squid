# SQUID host render benchmark (not run by ctest).
# SPDX-License-Identifier: MIT
add_executable(squid_bench_render bench_render.c)
target_link_libraries(squid_bench_render PRIVATE squid squid_waveforms)
target_include_directories(squid_bench_render PRIVATE ${SQUID_INTERNAL_INCLUDE_DIR})
target_compile_options(squid_bench_render PRIVATE -Wall -Wextra -Wshadow)
