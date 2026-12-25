/** @file
 * squid: TPS65185 register access through ESP-IDF's I2C driver (ESP-IDF only).
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "driver/i2c_master.h"
#include "squid_tps65185.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Access through an ESP-IDF I2C device at SQUID_TPS65185_I2C_ADDRESS. */
squid_tps65185_t squid_tps65185_on_i2c_device(i2c_master_dev_handle_t device);

#ifdef __cplusplus
}
#endif
