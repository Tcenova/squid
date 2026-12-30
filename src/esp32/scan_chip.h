/*
 * SQUID: names and registers that the scan backend needs and that differ between
 * chips or ESP-IDF versions. scan_lcd.c has no such branches: they go here or
 * into the feed.
 *
 * About the S31's LCD_CAM block: it has a second clock gate and divider inside
 * its own LCD_CLOCK register (clk_en, lcd_clk_sel, lcd_clkm_div_num). They
 * reset to clock off and divide by 4 (soc/lcd_cam_struct.h), and ESP-IDF 6.1's
 * hal/lcd_ll.h never writes them: squid_chip_open_lcd_clock_gate() does.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_attr.h"
#include "esp_clk_tree.h"
#include "esp_err.h"
#include "esp_idf_version.h"
#include "esp_private/esp_clk_tree_common.h"
#include "esp_private/gdma.h"
#include "hal/lcd_ll.h"
#include "sdkconfig.h"
#include "soc/gpio_struct.h"
#include "soc/io_mux_reg.h"

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
#include "hal/lcd_periph.h"
#else
#include "soc/lcd_periph.h"
#endif

/** lcd_ll_enable_auto_next_frame() for an interrupt that runs while the cache
 * may be off: without optimisation ESP-IDF's is a function in flash. */
FORCE_INLINE_ATTR void squid_chip_set_auto_next_frame(lcd_cam_dev_t* lcd_device, bool enabled) {
    lcd_device->lcd_misc.lcd_next_frame_en = enabled;
}

/* ---- ESP32-S31 ---- */
#if CONFIG_IDF_TARGET_ESP32S31

/** The LCD_CAM interrupt for an empty FIFO. */
#define SQUID_CHIP_LCD_UNDERRUN_EVENT LCD_LL_EVENT_UNDERRUN

/** Selects LCD_CAM's core clock. Only inside PERIPH_RCC_ACQUIRE_ATOMIC. */
#define SQUID_CHIP_SELECT_LCD_CORE_CLOCK(panel_id)                       \
    do {                                                                 \
        lcd_ll_select_core_clk_src((panel_id), LCD_CORE_CLK_SRC_DEFAULT); \
        lcd_ll_set_core_clock_divider((panel_id), 2, 0, 0);              \
    } while (0)

/** Claims or releases the source of the core clock. */
static inline esp_err_t squid_chip_enable_lcd_core_clock_source(bool enable) {
    return esp_clk_tree_enable_src((soc_module_clk_t)LCD_CORE_CLK_SRC_DEFAULT, enable);
}

/** The gate inside LCD_CAM: on, the 160 MHz input, no further division. */
static inline void squid_chip_open_lcd_clock_gate(lcd_cam_dev_t* lcd_device) {
    lcd_device->lcd_clock.clk_en = 1;
    lcd_device->lcd_clock.lcd_clk_sel = 2;
    lcd_device->lcd_clock.lcd_clkm_div_num = 1;
    lcd_device->lcd_clock.lcd_clkm_div_a = 0;
    lcd_device->lcd_clock.lcd_clkm_div_b = 0;
}

/** Makes LCD_CAM take over the settings written since the last time. */
FORCE_INLINE_ATTR void squid_chip_apply_lcd_settings(lcd_cam_dev_t* lcd_device) {
    lcd_device->lcd_user.lcd_update_reg = 1;
}

/** The peripheral signal that the GPIO matrix sends to a pin. */
FORCE_INLINE_ATTR uint32_t squid_chip_get_output_signal(int gpio_number) {
    return GPIO.func_out_sel_cfg[gpio_number].out_sel;
}

FORCE_INLINE_ATTR void squid_chip_set_output_signal(int gpio_number, uint32_t signal_index) {
    GPIO.func_out_sel_cfg[gpio_number].out_sel = signal_index;
}

/** The IO_MUX function that puts data line `bit` on `gpio_number` without the
 * GPIO matrix, or -1 when that pin is not the line's own. */
static inline int squid_chip_get_direct_data_function(int panel_id, int bit, int gpio_number) {
    const soc_lcd_iomux_pin_desc_t* pin = &soc_lcd_rgb_iomux_descs[panel_id].data_pins[bit];
    return gpio_number == pin->gpio_num ? pin->func : -1;
}

/* ---- ESP32-S3 ---- */
#elif CONFIG_IDF_TARGET_ESP32S3

/** The S3's LCD_CAM does not report an empty FIFO. */
#define SQUID_CHIP_LCD_UNDERRUN_EVENT 0u

/** No core clock of its own: the LCD clock drives the whole block. */
#define SQUID_CHIP_SELECT_LCD_CORE_CLOCK(panel_id) ((void)(panel_id))

static inline esp_err_t squid_chip_enable_lcd_core_clock_source(bool enable) {
    (void)enable;
    return ESP_OK;
}

/** No second clock gate either. */
static inline void squid_chip_open_lcd_clock_gate(lcd_cam_dev_t* lcd_device) { (void)lcd_device; }

FORCE_INLINE_ATTR void squid_chip_apply_lcd_settings(lcd_cam_dev_t* lcd_device) {
    lcd_device->lcd_user.lcd_update = 1;
}

FORCE_INLINE_ATTR uint32_t squid_chip_get_output_signal(int gpio_number) {
    return GPIO.func_out_sel_cfg[gpio_number].func_sel;
}

FORCE_INLINE_ATTR void squid_chip_set_output_signal(int gpio_number, uint32_t signal_index) {
    GPIO.func_out_sel_cfg[gpio_number].func_sel = signal_index;
}

/** Every data line goes through the GPIO matrix. */
static inline int squid_chip_get_direct_data_function(int panel_id, int bit, int gpio_number) {
    (void)panel_id;
    (void)bit;
    (void)gpio_number;
    return -1;
}

/** Allocates a channel of the AHB GDMA, its interrupt safe while the cache is off. */
static inline esp_err_t squid_chip_new_dma_channel(gdma_channel_handle_t* channel_out) {
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
    gdma_channel_alloc_config_t config = {.flags.isr_cache_safe = true};
    return gdma_new_ahb_channel(&config, channel_out, NULL);
#else
    gdma_channel_alloc_config_t config = {
        .direction = GDMA_CHANNEL_DIRECTION_TX,
        .flags.isr_cache_safe = true,
    };
    return gdma_new_ahb_channel(&config, channel_out);
#endif
}

/*
 * ESP-IDF 5.5 (PlatformIO platforms that are still on it): the calls and names
 * of 6.1 that it has in another form. The transfer buffer calls do nothing on
 * the S3 in 6.1 either.
 */
#if ESP_IDF_VERSION < ESP_IDF_VERSION_VAL(6, 0, 0)
typedef __typeof__(lcd_periph_rgb_signals.panels[0]) soc_lcd_rgb_signal_desc_t;
#define soc_lcd_rgb_signals (lcd_periph_rgb_signals.panels)
#define lcd_ll_select_clk_src(panel_id, source) lcd_ll_select_clk_src(LCD_LL_GET_HW(panel_id), (source))
#define lcd_ll_set_group_clock_coeff(panel_id, integer, denominator, numerator) \
    lcd_ll_set_group_clock_coeff(LCD_LL_GET_HW(panel_id), (integer), (denominator), (numerator))
#define lcd_ll_enable_color_convert lcd_ll_enable_rgb_yuv_convert
#define lcd_ll_mem_set_low_power_mode(lcd_device, mode) ((void)(lcd_device))
#define lcd_ll_mem_power_by_pmu(lcd_device) ((void)(lcd_device))
#define lcd_ll_enable_trans_buffer(lcd_device, enable) ((void)(lcd_device))
#endif

#endif
