/* Host stub, see README.md. A device handle carries the device's address; the
 * transfers are implemented in test_tps65185_power.c. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
typedef void* i2c_master_bus_handle_t;
typedef void* i2c_master_dev_handle_t;
#define I2C_CLK_SRC_DEFAULT 0
#define I2C_ADDR_BIT_LEN_7 0
typedef struct {
    int i2c_port, sda_io_num, scl_io_num, clk_source;
    uint8_t glitch_ignore_cnt;
    struct { bool enable_internal_pullup; } flags;
} i2c_master_bus_config_t;
typedef struct {
    int dev_addr_length;
    uint16_t device_address;
    uint32_t scl_speed_hz;
} i2c_device_config_t;
static inline esp_err_t i2c_new_master_bus(const i2c_master_bus_config_t* config, i2c_master_bus_handle_t* bus_out) {
    (void)config;
    *bus_out = (void*)1;
    return ESP_OK;
}
static inline esp_err_t i2c_del_master_bus(i2c_master_bus_handle_t bus) { (void)bus; return ESP_OK; }
static inline esp_err_t i2c_master_bus_add_device(i2c_master_bus_handle_t bus, const i2c_device_config_t* config,
                                                  i2c_master_dev_handle_t* device_out) {
    (void)bus;
    *device_out = (void*)(uintptr_t)config->device_address;
    return ESP_OK;
}
static inline esp_err_t i2c_master_bus_rm_device(i2c_master_dev_handle_t device) { (void)device; return ESP_OK; }
esp_err_t i2c_master_transmit(i2c_master_dev_handle_t device, const uint8_t* bytes, size_t byte_count,
                              int timeout_ms);
esp_err_t i2c_master_transmit_receive(i2c_master_dev_handle_t device, const uint8_t* bytes, size_t byte_count,
                                      uint8_t* reply, size_t reply_size, int timeout_ms);
