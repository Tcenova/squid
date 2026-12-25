/*
 * SQUID: TPS65185 on an ESP-IDF I2C device. See squid_tps65185_i2c.h.
 *
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_tps65185_i2c.h"

/* Every I2C transfer gives up after this long. */
#define I2C_TIMEOUT_MS 20

/* squid_tps65185_t.read_register on an ESP-IDF I2C device. */
static squid_err_t read_i2c_device_register(void* context, uint8_t register_address,
                                          uint8_t* value_out) {
    i2c_master_dev_handle_t device = context;
    esp_err_t result =
        i2c_master_transmit_receive(device, &register_address, 1, value_out, 1, I2C_TIMEOUT_MS);
    return result == ESP_OK ? SQUID_OK : SQUID_ERR_IO;
}

/* squid_tps65185_t.write_register on an ESP-IDF I2C device. */
static squid_err_t write_i2c_device_register(void* context, uint8_t register_address,
                                           uint8_t value) {
    i2c_master_dev_handle_t device = context;
    uint8_t message[2] = {register_address, value};
    esp_err_t result = i2c_master_transmit(device, message, sizeof(message), I2C_TIMEOUT_MS);
    return result == ESP_OK ? SQUID_OK : SQUID_ERR_IO;
}

squid_tps65185_t squid_tps65185_on_i2c_device(i2c_master_dev_handle_t device) {
    squid_tps65185_t chip = {
        .context = device,
        .read_register = read_i2c_device_register,
        .write_register = write_i2c_device_register,
    };
    return chip;
}
