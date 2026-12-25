idf_component_register(SRCS "scan_bringup_main.c" "signal_monitor.c"
                       PRIV_REQUIRES squid metalio_plus esp_driver_pcnt esp_driver_mcpwm esp_driver_gpio
                                     esp_timer heap freertos)
