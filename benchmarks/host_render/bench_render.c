/*
 * SQUID benchmark: CPU cost of rendering, on the host.
 *
 * Host numbers do not transfer to an ESP32 in absolute terms (different
 * core, caches and memory), but the ratios between versions and scenarios are
 * a useful guide. Target cycle counts need a run on hardware.
 *
 * Usage: squid_bench_render
 *
 * SPDX-License-Identifier: MIT
 */
#define _POSIX_C_SOURCE 199309L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "squid/squid_engine.h"
#include "kernels.h"
#include "squid/squid_pixels.h"
#include "squid/squid_timing.h"
#include "squid/squid_metalio_waveforms.h"

#define PANEL_WIDTH 1216
#define PANEL_HEIGHT 684
#define IMAGE_BYTES (PANEL_WIDTH / 2 * PANEL_HEIGHT)

static double now_seconds(void) {
    struct timespec time_now;
    clock_gettime(CLOCK_MONOTONIC, &time_now);
    return (double)time_now.tv_sec + (double)time_now.tv_nsec * 1e-9;
}

static unsigned random_state = 12345u;
static unsigned next_random(void) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state;
}

/* A frame sink that does nothing, so only the engine's own work is timed. */
static squid_err_t discard_frame(void* context, const uint8_t* const* drive_rows, int row_count,
                               int repeat_count) {
    (void)context;
    (void)drive_rows;
    (void)row_count;
    (void)repeat_count;
    return SQUID_OK;
}

/* ---- kernel comparison on one row ---- */

static void benchmark_kernels(const squid_waveform_phases_t* phases, int change_percent) {
    static uint8_t target_row[PANEL_WIDTH / 2] __attribute__((aligned(4)));
    static uint8_t glass_row[PANEL_WIDTH / 2] __attribute__((aligned(4)));
    static uint8_t transition_row[PANEL_WIDTH];
    static uint8_t drive_row[PANEL_WIDTH / 4] __attribute__((aligned(4)));
    for (int byte_index = 0; byte_index < PANEL_WIDTH / 2; byte_index++) {
        glass_row[byte_index] = (uint8_t)next_random();
    }
    memcpy(target_row, glass_row, sizeof(target_row));
    for (int pixel_index = 0; pixel_index < PANEL_WIDTH; pixel_index++) {
        if ((int)(next_random() % 100) < change_percent) {
            squid_level_set(target_row, pixel_index, (uint8_t)(next_random() & 15));
        }
    }
    squid_phase_lookup_t lookup;
    squid_phase_tables_t tables;
    squid_phase_lookup_build(&lookup, phases, 30);
    squid_phase_tables_build(&tables, &lookup, SQUID_PACKING_FIRST_PIXEL_HIGH_BITS, true);

    const int repetitions = 20000;
    volatile bool sink_value = false;
    double start = now_seconds();
    for (int repetition = 0; repetition < repetitions; repetition++) {
        squid_build_transition_row(target_row, glass_row, transition_row, PANEL_WIDTH);
        sink_value = squid_render_drive_row(&lookup, transition_row, drive_row, PANEL_WIDTH,
                                          SQUID_PACKING_FIRST_PIXEL_HIGH_BITS, true);
    }
    double reference_ns = (now_seconds() - start) / repetitions * 1e9;

    start = now_seconds();
    for (int repetition = 0; repetition < repetitions; repetition++) {
        sink_value = squid_render_drive_row_fast(&tables, target_row, glass_row, drive_row, PANEL_WIDTH);
    }
    double fast_ns = (now_seconds() - start) / repetitions * 1e9;
    (void)sink_value;
    printf("  row of %d px, %3d%% pixels changed: reference %7.0f ns, fast %6.0f ns  (%.1fx)\n",
           PANEL_WIDTH, change_percent, reference_ns, fast_ns, reference_ns / fast_ns);
}

/* ---- whole updates ---- */

typedef void (*image_painter_t)(uint8_t* image);

static void paint_random_grays(uint8_t* image) {
    for (int byte_index = 0; byte_index < IMAGE_BYTES; byte_index++) {
        image[byte_index] = (uint8_t)next_random();
    }
}

/* As paint_random_grays, but only black and white: the only targets DU can show. */
static void paint_random_black_and_white(uint8_t* image) {
    paint_random_grays(image);
    for (int byte_index = 0; byte_index < IMAGE_BYTES; byte_index++) {
        /* Each pixel's low bit decides: 0x1 -> 0xF, 0x0 -> 0x0. */
        image[byte_index] = (uint8_t)((image[byte_index] & 0x11) * 0xF);
    }
}

/* Black "text" on white: 8 x 12 pixel glyph cells with 30% black pixels,
 * on 16-pixel line pitch, leaving margins. Roughly a page of a book. */
static void paint_text_page(uint8_t* image) {
    memset(image, 0xFF, IMAGE_BYTES);
    for (int row = 40; row < PANEL_HEIGHT - 40; row++) {
        if (row % 16 >= 12) continue; /* line spacing */
        for (int pixel_index = 48; pixel_index < PANEL_WIDTH - 48; pixel_index++) {
            if (next_random() % 10 < 3) {
                squid_level_set(image + (size_t)row * (PANEL_WIDTH / 2), pixel_index, SQUID_LEVEL_BLACK);
            }
        }
    }
}

static void paint_white(uint8_t* image) {
    memset(image, 0xFF, IMAGE_BYTES);
}

static void benchmark_update(const char* label, image_painter_t paint_before,
                             image_painter_t paint_after, int mode, unsigned flags,
                             const squid_rect_t* area, double frame_ms) {
    static uint8_t before_image[IMAGE_BYTES] __attribute__((aligned(4)));
    static uint8_t after_image[IMAGE_BYTES] __attribute__((aligned(4)));
    paint_before(before_image);
    paint_after(after_image);

    squid_engine_config_t config = {
        .width = PANEL_WIDTH, .height = PANEL_HEIGHT, .packing = SQUID_PACKING_FIRST_PIXEL_HIGH_BITS};
    squid_engine_t* engine = NULL;
    if (squid_engine_create(&config, &engine) != SQUID_OK) exit(EXIT_FAILURE);
    squid_frame_sink_t sink = {.context = NULL, .scan_frame = discard_frame};
    squid_update_request_t request = {
        .target_image = after_image,
        .waveform = squid_waveform_metalio(),
        .mode = mode,
        .temperature_celsius = 25,
        .area = area,
        .flags = flags,
    };
    squid_update_stats_t stats;
    const int repetitions = 5;
    double total_seconds = 0;
    for (int repetition = 0; repetition < repetitions; repetition++) {
        memcpy(squid_engine_glass_state(engine), before_image, IMAGE_BYTES);
        double start = now_seconds();
        squid_engine_update(engine, &request, &sink, &stats);
        total_seconds += now_seconds() - start;
    }
    double cpu_ms = total_seconds / repetitions * 1e3;
    double scan_ms = stats.frames_scanned * frame_ms;
    printf("  %-34s CPU %6.2f ms | scan %6.1f ms | frames %2d scanned, %2d rendered | "
           "rows rendered %5d, skipped idle %5d\n",
           label, cpu_ms, scan_ms, stats.frames_scanned, stats.frames_rendered,
           stats.rows_rendered, stats.rows_skipped_idle_in_phase);
    squid_engine_destroy(engine);
}

int main(void) {
    squid_metalio_waveforms_init();
    const squid_waveform_phases_t* gc16 =
        squid_waveform_find_phases(squid_waveform_metalio(), SQUID_MODE_GC16, 25);
    squid_scan_timing_t timing;
    squid_timing_derive(&squid_panel_ED047TC2_1216, 160000000u, &timing, NULL);
    double frame_ms = timing.frame_us / 1000.0;

    printf("Kernels (one row)\n");
    benchmark_kernels(gc16, 100);
    benchmark_kernels(gc16, 20);
    benchmark_kernels(gc16, 2);

    printf("Whole updates on %dx%d (host CPU time; scan time is what the panel takes)\n",
           PANEL_WIDTH, PANEL_HEIGHT);
    squid_rect_t box = {.left = 500, .top = 400, .width = 200, .height = 120};
    benchmark_update("GC16 full, random grays", paint_random_grays, paint_random_grays,
                     SQUID_MODE_GC16, SQUID_UPDATE_DRIVE_ALL_PIXELS, NULL, frame_ms);
    benchmark_update("GC16 full, text page -> text page", paint_text_page, paint_text_page,
                     SQUID_MODE_GC16, SQUID_UPDATE_DRIVE_ALL_PIXELS, NULL, frame_ms);
    benchmark_update("GL16 diff, text page -> text page", paint_text_page, paint_text_page,
                     SQUID_MODE_GL16, 0, NULL, frame_ms);
    benchmark_update("DU diff, white -> text page", paint_white, paint_text_page, SQUID_MODE_DU, 0,
                     NULL, frame_ms);
    benchmark_update("DU diff, 200x120 box", paint_white, paint_random_black_and_white, SQUID_MODE_DU, 0, &box,
                     frame_ms);
    benchmark_update("GC16 unplanned, random grays", paint_random_grays, paint_random_grays,
                     SQUID_MODE_GC16, SQUID_UPDATE_DRIVE_ALL_PIXELS | SQUID_UPDATE_NO_PLANNING, NULL,
                     frame_ms);
    return EXIT_SUCCESS;
}
