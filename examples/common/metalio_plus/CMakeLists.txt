# The board the examples run on: a component of its own, not part of squid.
# SPDX-License-Identifier: MIT
idf_component_register(SRCS "squid_board_metalio_plus.c"
                       INCLUDE_DIRS "include"
                       REQUIRES squid esp_driver_i2c
                       PRIV_REQUIRES esp_driver_gpio heap log)
