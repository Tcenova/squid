Just enough of ESP-IDF and FreeRTOS to build the power, board and display code
of `src/esp/` on the host, for `test_tps65185_power.c` and `test_display.c`.
Time is simulated (`simulated_time.h`): delays advance `stub_time_us` and run
the timers that come due.
