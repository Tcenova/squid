/* Host stub, see README.md. The test never uses the I2C path. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
typedef void* i2c_master_dev_handle_t;
static inline esp_err_t i2c_master_transmit(i2c_master_dev_handle_t device, const uint8_t* bytes,
                                            size_t byte_count, int timeout_ms) {
    (void)device; (void)bytes; (void)byte_count; (void)timeout_ms;
    return ESP_FAIL;
}
static inline esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t device, const uint8_t* bytes,
                                                    size_t byte_count, uint8_t* reply, size_t reply_size,
                                                    int timeout_ms) {
    (void)device; (void)bytes; (void)byte_count; (void)reply; (void)reply_size; (void)timeout_ms;
    return ESP_FAIL;
}
