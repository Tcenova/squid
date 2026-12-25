/*
 * squid example: the display object (squid_display.h). Shows a grey ramp with a
 * full refresh, moves a square across it with partial and fast refreshes, and
 * powers the panel off.
 *
 * It powers the panel as soon as it starts. Run examples/scan_bringup and
 * examples/first_light on a new board first. To use another board, replace
 * squid_board_metalio_plus with its squid_board_t (docs/adding-a-board.md).
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "squid/squid_display.h"
#include "squid_board_metalio_plus.h"

/* This panel's VCOM in millivolts. 0 measures it at every start; a product
 * measures it once and stores it. */
#define PANEL_VCOM_MILLIVOLTS 0

#define SQUARE_PIXELS 96 /* even: two pixels share a byte */
#define SQUARE_STEPS 8

/* How long the rails stay up after an update, so that the next starts sooner. */
#define POWER_HOLD_MS 5000

static int image_width;
static int image_height;

static void fill_rectangle(uint8_t* image, int left, int top, int width, int height, uint8_t level) {
    for (int row = top; row < top + height; row++) {
        memset(image + (size_t)row * (image_width / 2) + left / 2, level << 4 | level, width / 2);
    }
}

/* White, with the 16 grey levels as a ramp along the bottom. */
static void paint_background(uint8_t* image) {
    fill_rectangle(image, 0, 0, image_width, image_height, SQUID_LEVEL_WHITE);
    int step_width = image_width / 16 & ~1;
    for (int level = 0; level < 16; level++) {
        fill_rectangle(image, level * step_width, image_height * 3 / 4, step_width, image_height / 4, (uint8_t)level);
    }
}

static bool show(squid_display_t* display, const uint8_t* image, squid_refresh_t refresh, const char* name) {
    squid_display_stats_t stats;
    squid_err_t result = squid_display_update(display, image, refresh, &stats);
    printf("%s: result %d, %lu ms (power-up %lu ms), %d frames\n", name, (int)result,
           (unsigned long)(stats.duration_us / 1000), (unsigned long)(stats.power_on_us / 1000),
           stats.update.frames_scanned);
    return result == SQUID_OK;
}

/* Moves the square from the left edge to the right. */
static bool move_square(squid_display_t* display, uint8_t* image, int top, squid_refresh_t refresh, const char* name) {
    int distance = (image_width - SQUARE_PIXELS) / SQUARE_STEPS & ~1;
    for (int step = 0; step <= SQUARE_STEPS; step++) {
        if (step > 0) {
            fill_rectangle(image, (step - 1) * distance, top, SQUARE_PIXELS, SQUARE_PIXELS, SQUID_LEVEL_WHITE);
        }
        fill_rectangle(image, step * distance, top, SQUARE_PIXELS, SQUARE_PIXELS, SQUID_LEVEL_BLACK);
        if (!show(display, image, refresh, name)) return false;
    }
    return true;
}

void app_main(void) {
    const squid_display_config_t config = {
        .board = &squid_board_metalio_plus,
        .vcom_millivolts = PANEL_VCOM_MILLIVOLTS,
        .power_hold_ms = POWER_HOLD_MS,
    };
    image_width = config.board->panel->width;
    image_height = config.board->panel->height;
    /* Created first: this also switches off a panel left powered by a crash. */
    squid_display_t* display = NULL;
    if (squid_display_create(&config, &display) != SQUID_OK) {
        printf("display creation failed\n");
        return;
    }
    uint8_t* image = heap_caps_aligned_alloc(16, (size_t)image_width / 2 * image_height, MALLOC_CAP_SPIRAM);
    if (!image) {
        printf("image allocation failed\n");
        squid_display_destroy(display);
        return;
    }
    if (!PANEL_VCOM_MILLIVOLTS) {
        int millivolts = 0;
        squid_err_t result = squid_display_calibrate_vcom(display, &millivolts);
        printf("VCOM calibration: result %d, %d mV\n", (int)result, millivolts);
        if (result != SQUID_OK) {
            printf("VCOM unknown: nothing is drawn\n");
            squid_display_destroy(display);
            return;
        }
    }

    paint_background(image);
    if (show(display, image, SQUID_REFRESH_FULL, "full") &&
        move_square(display, image, SQUARE_PIXELS / 2, SQUID_REFRESH_PARTIAL, "partial")) {
        move_square(display, image, SQUARE_PIXELS * 2, SQUID_REFRESH_FAST, "fast");
    }
    printf("power off: result %d\n", (int)squid_display_power_off(display));
}
