// Links every part of SQUID that a display uses. Not meant to run.
// SPDX-License-Identifier: MIT
#include <Arduino.h>

#include "squid/squid_display.h"
#include "squid/squid_dma_copier.h"
#include "squid/squid_metalio_waveforms.h"
#include "squid/squid_tps65185_i2c.h"
#include "squid/squid_tps65185_power.h"

static squid_err_t read_chip(void*, uint8_t, uint8_t*) { return SQUID_ERR_IO; }
static squid_err_t write_chip(void*, uint8_t, uint8_t) { return SQUID_ERR_IO; }
static squid_err_t set_lines(void*, bool, bool, bool) { return SQUID_ERR_IO; }
static squid_err_t read_power_good(void*, bool*) { return SQUID_ERR_IO; }
static squid_err_t set_output_enable(void*, bool) { return SQUID_ERR_IO; }

static squid_err_t create_power(void*, const squid_power_options_t* options, squid_power_ops_t* power_out) {
    squid_tps65185_power_config_t power_chip = {};
    power_chip.chip.read_register = read_chip;
    power_chip.chip.write_register = write_chip;
    power_chip.set_control_lines = set_lines;
    power_chip.read_power_good = read_power_good;
    power_chip.set_output_enable = set_output_enable;
    power_chip.vcom_millivolts = 1500;
    return squid_tps65185_create_ops(&power_chip, options, power_out);
}

static squid_err_t get_waveforms(void*, squid_display_waveforms_t* waveforms_out) {
    squid_metalio_waveforms_init();
    waveforms_out->full = squid_waveform_metalio();
    return SQUID_OK;
}

void setup() {
    static squid_board_t board = {};
    board.panel = &squid_panel_ED047TC1;
    board.create_power = create_power;
    board.get_waveforms = get_waveforms;
    squid_display_config_t config = {};
    config.board = &board;
    squid_display_t* display = nullptr;
    if (squid_display_create(&config, &display) != SQUID_OK) return;
    squid_display_update(display, nullptr, SQUID_REFRESH_FULL, nullptr);
    squid_display_destroy(display);
    squid_tps65185_on_i2c_device(nullptr);
}

void loop() {}
