# The board the examples run on: a component of its own, not part of SQUID.
# SPDX-License-Identifier: MIT
idf_component_register(SRCS "squid_board_metalio_plus.c"
                       INCLUDE_DIRS "include"
                       REQUIRES squid
                       PRIV_REQUIRES esp_driver_gpio esp_driver_i2c log)
