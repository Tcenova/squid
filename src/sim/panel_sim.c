/*
 * SQUID: host panel simulator (see squid_sim.h for the model and its limits).
 * SPDX-License-Identifier: MIT
 */
#include <stdlib.h>
#include <string.h>

#include "squid/squid_pixels.h"
#include "squid/squid_sim.h"

/* Default push strength: an arbitrary value that reaches near-black or
 * near-white in roughly 20 pushes, about the length of a DU waveform. */
#define DEFAULT_PUSH_STRENGTH 0.15f

/* Pixels in the model. */
static size_t pixel_count(const squid_sim_panel_t* panel) {
    return (size_t)panel->width * (size_t)panel->height;
}

squid_err_t squid_sim_panel_init(squid_sim_panel_t* panel, int width, int height,
                             squid_code_packing_t packing) {
    if (!panel || width <= 0 || height <= 0 || width % 4 != 0) return SQUID_ERR_ARG;
    memset(panel, 0, sizeof(*panel));
    panel->width = width;
    panel->height = height;
    panel->packing = packing;
    panel->black_push_strength = DEFAULT_PUSH_STRENGTH;
    panel->white_push_strength = DEFAULT_PUSH_STRENGTH;
    panel->reflectance = malloc(sizeof(float) * pixel_count(panel));
    panel->net_drive = calloc(pixel_count(panel), sizeof(int32_t));
    if (!panel->reflectance || !panel->net_drive) {
        squid_sim_panel_free(panel);
        return SQUID_ERR_NO_MEM;
    }
    squid_sim_panel_fill_reflectance(panel, 1.0f);
    return SQUID_OK;
}

void squid_sim_panel_free(squid_sim_panel_t* panel) {
    if (!panel) return;
    free(panel->reflectance);
    free(panel->net_drive);
    panel->reflectance = NULL;
    panel->net_drive = NULL;
}

void squid_sim_panel_fill_reflectance(squid_sim_panel_t* panel, float reflectance) {
    for (size_t pixel = 0; pixel < pixel_count(panel); pixel++) {
        panel->reflectance[pixel] = reflectance;
    }
}

void squid_sim_panel_reset_net_drive(squid_sim_panel_t* panel) {
    memset(panel->net_drive, 0, sizeof(int32_t) * pixel_count(panel));
}

/* Apply one frame's row of drive codes to one row of the model. */
static void apply_drive_row(squid_sim_panel_t* panel, int row, const uint8_t* drive_row) {
    float* row_reflectance = &panel->reflectance[(size_t)row * panel->width];
    int32_t* row_net_drive = &panel->net_drive[(size_t)row * panel->width];
    for (int pixel_index = 0; pixel_index < panel->width; pixel_index++) {
        uint8_t drive_code = squid_drive_code_get(drive_row, pixel_index, panel->packing);
        float* reflectance = &row_reflectance[pixel_index];
        if (drive_code == SQUID_DRIVE_TOWARD_BLACK) {
            *reflectance -= *reflectance * panel->black_push_strength;
            row_net_drive[pixel_index] -= 1;
            panel->pushes_applied++;
        } else if (drive_code == SQUID_DRIVE_TOWARD_WHITE) {
            *reflectance += (1.0f - *reflectance) * panel->white_push_strength;
            row_net_drive[pixel_index] += 1;
            panel->pushes_applied++;
        }
    }
}

squid_err_t squid_sim_panel_scan_frame(void* context, const uint8_t* const* drive_rows,
                                   int row_count, int repeat_count) {
    squid_sim_panel_t* panel = context;
    if (!panel || !drive_rows || row_count != panel->height || repeat_count < 1) {
        return SQUID_ERR_ARG;
    }
    for (int repeat = 0; repeat < repeat_count; repeat++) {
        for (int row = 0; row < row_count; row++) {
            apply_drive_row(panel, row, drive_rows[row]);
        }
        panel->frames_applied++;
    }
    return SQUID_OK;
}

int32_t squid_sim_panel_max_abs_net_drive(const squid_sim_panel_t* panel) {
    int32_t largest = 0;
    for (size_t pixel = 0; pixel < pixel_count(panel); pixel++) {
        int32_t magnitude = panel->net_drive[pixel] < 0 ? -panel->net_drive[pixel]
                                                        : panel->net_drive[pixel];
        if (magnitude > largest) largest = magnitude;
    }
    return largest;
}

squid_err_t squid_sim_panel_write_png(const squid_sim_panel_t* panel, const char* path) {
    uint8_t* gray_pixels = malloc(pixel_count(panel));
    if (!gray_pixels) return SQUID_ERR_NO_MEM;
    for (size_t pixel = 0; pixel < pixel_count(panel); pixel++) {
        float scaled = panel->reflectance[pixel] * 255.0f + 0.5f;
        if (scaled < 0.0f) scaled = 0.0f;
        if (scaled > 255.0f) scaled = 255.0f;
        gray_pixels[pixel] = (uint8_t)scaled;
    }
    squid_err_t result = squid_png_write_gray8(path, gray_pixels, panel->width, panel->height);
    free(gray_pixels);
    return result;
}

squid_err_t squid_png_write_levels4(const char* path, const uint8_t* image, int width, int height) {
    if (!image || width <= 0 || height <= 0 || width % 2 != 0) return SQUID_ERR_ARG;
    uint8_t* gray_pixels = malloc((size_t)width * height);
    if (!gray_pixels) return SQUID_ERR_NO_MEM;
    const int image_row_bytes = width / 2;
    for (int row = 0; row < height; row++) {
        const uint8_t* image_row = image + (size_t)row * image_row_bytes;
        for (int pixel_index = 0; pixel_index < width; pixel_index++) {
            /* 17 = 255 / 15: maps level 0..15 onto 0..255 exactly. */
            gray_pixels[(size_t)row * width + pixel_index] =
                (uint8_t)(squid_level_get(image_row, pixel_index) * 17);
        }
    }
    squid_err_t result = squid_png_write_gray8(path, gray_pixels, width, height);
    free(gray_pixels);
    return result;
}
