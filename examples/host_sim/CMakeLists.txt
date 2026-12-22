# squid host simulation example.
# SPDX-License-Identifier: MIT
add_executable(squid_host_sim main.c)
target_link_libraries(squid_host_sim PRIVATE squid squid_sim squid_waveforms)
target_compile_options(squid_host_sim PRIVATE -Wall -Wextra -Wshadow)
