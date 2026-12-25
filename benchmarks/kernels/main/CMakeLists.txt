idf_component_register(SRCS "kernel_bench_main.c" "frame_bench.c"
                       # The kernels are internal to SQUID: not in its public headers.
                       PRIV_INCLUDE_DIRS "../../../src/core"
                       PRIV_REQUIRES squid esp_hw_support esp_timer heap freertos esp_driver_dma)
