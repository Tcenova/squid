Just enough of ESP-IDF and FreeRTOS to build `src/esp/tps65185.c` and
`src/esp/tps65185_power.c` on the host for `test_tps65185_power.c`. Time is
simulated: delays advance `stub_time_us` and run the timers that come due.
