Just enough of ESP-IDF and FreeRTOS to build `src/esp/tps65185.c`,
`src/esp/tps65185_power.c` and `src/esp/board_metalio_plus.c` on the host for
`test_tps65185_power.c`. Time is simulated: delays advance `stub_time_us` and
run the timers that come due.
