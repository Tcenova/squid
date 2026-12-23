/*
 * squid example: simulate updates on the Metalio E-Ink4-Plus panel (host only).
 *
 * 1. Full GC16 update from white to a test pattern (16 gray bands and a
 *    checkerboard), driving every pixel.
 * 2. Differential DU update of a small rectangle.
 * 3. Derives the panel's scan timing and writes a VCD of the first lines of
 *    the first frame, to open in PulseView or GTKWave.
 *
 * Usage: squid_host_sim [output-directory]     (default: current directory)
 * Writes target_*.png (what was asked for), panel_*.png (what the simulated
 * panel shows) and frame_start.vcd, creating the directory if needed. Exits
 * with a failure if any file could not be written.
 *
 * SPDX-License-Identifier: MIT
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "squid/squid_engine.h"
#include "squid/squid_pixels.h"
#include "squid/squid_sim.h"
#include "squid/squid_timing.h"
#include "squid/squid_metalio_waveforms.h"

#define LCD_PERIPHERAL_CLOCK_HZ 160000000u /* ESP32-S31 LCD_CAM clock */
#define VCD_ROWS_KEPT 3                    /* data rows copied out of the first frame */
#define VCD_LINES 6                        /* lead-in lines + a few data rows */

/*
 * A sink that forwards frames to the simulated panel and keeps a copy of the
 * first rows of the first frame, for the VCD.
 */
typedef struct {
    squid_sim_panel_t* panel;
    int drive_row_bytes;
    bool first_frame_kept;
    uint8_t kept_rows[VCD_ROWS_KEPT][1216 / 4];
} recording_panel_sink_t;

static squid_err_t recording_panel_scan_frame(void* context, const uint8_t* const* drive_rows,
                                            int row_count, int repeat_count) {
    recording_panel_sink_t* recorder = context;
    if (!recorder->first_frame_kept) {
        for (int row = 0; row < VCD_ROWS_KEPT && row < row_count; row++) {
            memcpy(recorder->kept_rows[row], drive_rows[row], (size_t)recorder->drive_row_bytes);
        }
        recorder->first_frame_kept = true;
    }
    return squid_sim_panel_scan_frame(recorder->panel, drive_rows, row_count, repeat_count);
}

static void print_stats(const char* label, const squid_update_stats_t* stats,
                        const squid_scan_timing_t* timing) {
    printf("%s\n", label);
    printf("  waveform phases %d, idle edge phases skipped %d\n", stats->waveform_phases,
           stats->skipped_phases);
    printf("  frames scanned %d, frames rendered %d (%.0f%% of the scans)\n",
           stats->frames_scanned, stats->frames_rendered,
           stats->frames_scanned ? 100.0 * stats->frames_rendered / stats->frames_scanned : 0.0);
    printf("  dirty rows %d, rows rendered %d, row slots sent as the shared zero row %d\n",
           stats->dirty_rows, stats->rows_rendered, stats->rows_sent_as_zero);
    printf("  scan time at %.2f ms per frame: %.1f ms\n", timing->frame_us / 1000.0,
           stats->frames_scanned * timing->frame_us / 1000.0);
}

/* 16 vertical gray bands in the top half, a 32-pixel checkerboard below. */
static void draw_test_pattern(uint8_t* image, int width, int height) {
    int row_bytes = width / 2;
    for (int row = 0; row < height; row++) {
        for (int pixel_index = 0; pixel_index < width; pixel_index++) {
            uint8_t level;
            if (row < height / 2) {
                level = (uint8_t)(pixel_index * SQUID_LEVEL_COUNT / width);
            } else {
                bool dark_square = ((pixel_index / 32) + (row / 32)) % 2 == 0;
                level = dark_square ? SQUID_LEVEL_BLACK : SQUID_LEVEL_WHITE;
            }
            squid_level_set(image + (size_t)row * row_bytes, pixel_index, level);
        }
    }
}

/* A black frame with a white inside, written into `image` within `box`. */
static void draw_box(uint8_t* image, int width, const squid_rect_t* box) {
    int row_bytes = width / 2;
    for (int row = box->top; row < box->top + box->height; row++) {
        for (int pixel_index = box->left; pixel_index < box->left + box->width; pixel_index++) {
            bool on_border = row < box->top + 8 || row >= box->top + box->height - 8 ||
                             pixel_index < box->left + 8 ||
                             pixel_index >= box->left + box->width - 8;
            squid_level_set(image + (size_t)row * row_bytes, pixel_index,
                          on_border ? SQUID_LEVEL_BLACK : SQUID_LEVEL_WHITE);
        }
    }
}

static int failed_writes; /* files that could not be written */

static void write_or_warn(squid_err_t result, const char* path) {
    if (result == SQUID_OK) {
        printf("  wrote %s\n", path);
    } else {
        fprintf(stderr, "  could not write %s (error %d)\n", path, result);
        failed_writes++;
    }
}

int main(int argument_count, char** arguments) {
    const char* output_directory = argument_count > 1 ? arguments[1] : ".";
    if (mkdir(output_directory, 0777) != 0 && errno != EEXIST) {
        fprintf(stderr, "could not create %s: %s\n", output_directory, strerror(errno));
        return EXIT_FAILURE;
    }
    const squid_panel_timing_t* panel_timing = &squid_panel_ED047TC2_1216;
    const int width = panel_timing->width;
    const int height = panel_timing->height;
    const squid_code_packing_t packing = SQUID_PACKING_FIRST_PIXEL_HIGH_BITS; /* Metalio S31 board */
    char path[512];

    squid_scan_timing_t timing;
    squid_timing_report_t timing_report;
    squid_err_t timing_result =
        squid_timing_derive(panel_timing, LCD_PERIPHERAL_CLOCK_HZ, &timing, &timing_report);
    printf("%s: %u-clock lines (%u ns), CKV %u ns high / %u ns low, %u lines, %.3f ms per frame\n",
           panel_timing->name, timing.line_clocks, timing.line_ns, timing.gate_clock_high_ns,
           timing.gate_clock_low_ns, timing.frame_lines, timing.frame_us / 1000.0);
    for (int issue_index = 0; issue_index < timing_report.issue_count; issue_index++) {
        printf("  timing issue: %s\n", timing_report.issues[issue_index]);
    }
    if (timing_result != SQUID_OK) return EXIT_FAILURE;

    squid_metalio_waveforms_init();
    squid_engine_config_t engine_config = {.width = width, .height = height, .packing = packing};
    squid_engine_t* engine = NULL;
    squid_sim_panel_t panel;
    if (squid_engine_create(&engine_config, &engine) != SQUID_OK ||
        squid_sim_panel_init(&panel, width, height, packing) != SQUID_OK) {
        fprintf(stderr, "out of memory\n");
        return EXIT_FAILURE;
    }
    static recording_panel_sink_t recorder;
    recorder.panel = &panel;
    recorder.drive_row_bytes = width / 4;
    squid_frame_sink_t sink = {.context = &recorder, .scan_frame = recording_panel_scan_frame};

    size_t image_bytes = (size_t)width / 2 * height;
    uint8_t* target_image = malloc(image_bytes);
    if (!target_image) return EXIT_FAILURE;

    /* 1. Full GC16 update to the test pattern. */
    draw_test_pattern(target_image, width, height);
    squid_update_request_t request = {
        .target_image = target_image,
        .waveform = squid_waveform_metalio(),
        .mode = SQUID_MODE_GC16,
        .temperature_celsius = 25,
        .area = NULL,
        .flags = SQUID_UPDATE_DRIVE_ALL_PIXELS,
    };
    squid_update_stats_t stats;
    if (squid_engine_update(engine, &request, &sink, &stats) != SQUID_OK) return EXIT_FAILURE;
    print_stats("GC16 full update, white -> test pattern", &stats, &timing);
    printf("  largest net drive on any pixel: %d pushes\n", squid_sim_panel_max_abs_net_drive(&panel));
    snprintf(path, sizeof(path), "%s/target_1_gc16.png", output_directory);
    write_or_warn(squid_png_write_levels4(path, target_image, width, height), path);
    snprintf(path, sizeof(path), "%s/panel_1_gc16.png", output_directory);
    write_or_warn(squid_sim_panel_write_png(&panel, path), path);

    /* The VCD shows the first frame of that update. */
    const uint8_t* kept_row_pointers[VCD_ROWS_KEPT];
    for (int row = 0; row < VCD_ROWS_KEPT; row++) kept_row_pointers[row] = recorder.kept_rows[row];
    snprintf(path, sizeof(path), "%s/frame_start.vcd", output_directory);
    write_or_warn(squid_vcd_write_scan(path, &timing, panel_timing->lead_in_lines, kept_row_pointers,
                                     VCD_ROWS_KEPT, VCD_LINES),
                  path);

    /* 2. Differential DU update of a small box. */
    squid_rect_t box = {.left = 500, .top = 400, .width = 200, .height = 120};
    draw_box(target_image, width, &box);
    request.mode = SQUID_MODE_DU;
    request.area = &box;
    request.flags = 0;
    if (squid_engine_update(engine, &request, &sink, &stats) != SQUID_OK) return EXIT_FAILURE;
    print_stats("DU partial update, 200 x 120 box", &stats, &timing);
    snprintf(path, sizeof(path), "%s/target_2_du.png", output_directory);
    write_or_warn(squid_png_write_levels4(path, target_image, width, height), path);
    snprintf(path, sizeof(path), "%s/panel_2_du.png", output_directory);
    write_or_warn(squid_sim_panel_write_png(&panel, path), path);

    free(target_image);
    squid_sim_panel_free(&panel);
    squid_engine_destroy(engine);
    return failed_writes == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
