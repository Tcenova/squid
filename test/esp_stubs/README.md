Just enough of ESP-IDF and FreeRTOS to build the display object, the power chip
driver and the example board on the host, for `test_tps65185_power.c` and `test_display.c`.
Time is simulated (`simulated_time.h`): delays advance `stub_time_us` and run
the timers that come due.
