/*
 * SQUID tests: update engine (src/core/engine.c), using the simulator and a
 * recording sink.
 * SPDX-License-Identifier: MIT
 */
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "squid/squid_engine.h"
#include "kernels.h"
#include "squid/squid_pixels.h"
#include "squid/squid_sim.h"
#include "squid/squid_metalio_waveforms.h"
#include "test_framework.h"
#include "synthetic_waveforms.h"

#define PANEL_WIDTH 64
#define PANEL_HEIGHT 24
#define IMAGE_BYTES (PANEL_WIDTH / 2 * PANEL_HEIGHT)

/* ---- a sink that records which pixels were ever driven ---- */

typedef struct {
    squid_code_packing_t packing;
    int frames_received;
    int scans_received; /* frames counted with their repeats */
    bool pixel_was_driven[PANEL_HEIGHT][PANEL_WIDTH];
    const uint8_t* first_zero_row_pointer;
    bool zero_rows_share_one_pointer;
    int fail_on_frame; /* return an error on this frame number (1-based); 0 = never */
    bool last_frame_was_all_hold; /* of the frames accepted */
} recording_sink_t;

static squid_err_t recording_sink_scan_frame(void* context, const uint8_t* const* drive_rows,
                                           int row_count, int repeat_count) {
    recording_sink_t* recorder = context;
    recorder->frames_received++;
    if (recorder->fail_on_frame == recorder->frames_received) return SQUID_ERR_SINK;
    recorder->scans_received += repeat_count;
    recorder->last_frame_was_all_hold = true;
    for (int row = 0; row < row_count; row++) {
        bool row_is_all_hold = true;
        for (int pixel_index = 0; pixel_index < PANEL_WIDTH; pixel_index++) {
            if (squid_drive_code_get(drive_rows[row], pixel_index, recorder->packing) !=
                SQUID_DRIVE_HOLD) {
                recorder->pixel_was_driven[row][pixel_index] = true;
                row_is_all_hold = false;
                recorder->last_frame_was_all_hold = false;
            }
        }
        if (row_is_all_hold) {
            if (!recorder->first_zero_row_pointer) recorder->first_zero_row_pointer = drive_rows[row];
            if (drive_rows[row] != recorder->first_zero_row_pointer) {
                recorder->zero_rows_share_one_pointer = false;
            }
        }
    }
    return SQUID_OK;
}

static void recording_sink_reset(recording_sink_t* recorder, squid_code_packing_t packing) {
    memset(recorder, 0, sizeof(*recorder));
    recorder->packing = packing;
    recorder->zero_rows_share_one_pointer = true;
}

static squid_frame_sink_t recording_sink(recording_sink_t* recorder) {
    squid_frame_sink_t sink = {.context = recorder, .scan_frame = recording_sink_scan_frame};
    return sink;
}

/* ---- helpers ---- */

/* The whole suite runs four times: without and with the transition buffer,
 * then with the transition buffer and a band copier in each of its modes. */
static bool engines_use_transition_buffer;

/*
 * Test row copier (squid_row_copier_t). Eager mode copies inside start_copy,
 * so a slot refilled before its band was rendered shows up as wrong frames.
 * Deferred mode copies only inside wait_copies, so a band read before it was
 * waited for shows up the same way. Copies are recorded and done in order.
 */
typedef enum { COPIER_OFF, COPIER_EAGER, COPIER_DEFERRED } copier_mode_t;
#define TEST_COPIER_MAX_PENDING 64
typedef struct {
    copier_mode_t mode;
    void* destinations[TEST_COPIER_MAX_PENDING];
    const void* sources[TEST_COPIER_MAX_PENDING];
    size_t sizes[TEST_COPIER_MAX_PENDING];
    uint32_t started;       /* since begin_frame */
    uint32_t completed;     /* since begin_frame */
    int fail_at_start;      /* > 0: that start_copy (counted over the update) fails */
    int starts_this_update;
    int max_outstanding;    /* most copies started but not completed at once */
} test_copier_t;

static copier_mode_t engines_copier_mode;
static test_copier_t test_copier;
static uint8_t test_band_buffer[4 * 8 * PANEL_WIDTH] __attribute__((aligned(16)));

static void test_copier_begin_frame(void* context) {
    test_copier_t* copier = context;
    CHECK_EQUAL_INT((int)copier->started, (int)copier->completed); /* nothing outstanding */
    copier->started = 0;
    copier->completed = 0;
    /* Stale data from the last frame must never be used: poison the ring. */
    memset(test_band_buffer, 0xEE, sizeof(test_band_buffer));
}

static void test_copier_complete_one(test_copier_t* copier) {
    uint32_t index = copier->completed % TEST_COPIER_MAX_PENDING;
    memcpy(copier->destinations[index], copier->sources[index], copier->sizes[index]);
    copier->completed++;
}

static squid_err_t test_copier_start(void* context, void* destination, const void* source,
                                   size_t size) {
    test_copier_t* copier = context;
    copier->starts_this_update++;
    if (copier->fail_at_start > 0 && copier->starts_this_update == copier->fail_at_start) {
        return SQUID_ERR_IO;
    }
    CHECK(copier->started - copier->completed < TEST_COPIER_MAX_PENDING);
    uint32_t index = copier->started % TEST_COPIER_MAX_PENDING;
    copier->destinations[index] = destination;
    copier->sources[index] = source;
    copier->sizes[index] = size;
    copier->started++;
    int outstanding = (int)(copier->started - copier->completed);
    if (outstanding > copier->max_outstanding) copier->max_outstanding = outstanding;
    if (copier->mode == COPIER_EAGER) test_copier_complete_one(copier);
    return SQUID_OK;
}

static squid_err_t test_copier_wait(void* context, uint32_t copy_count) {
    test_copier_t* copier = context;
    CHECK(copy_count <= copier->started);
    while (copier->completed < copy_count) test_copier_complete_one(copier);
    return SQUID_OK;
}

static const squid_row_copier_t test_row_copier = {
    .context = &test_copier,
    .begin_frame = test_copier_begin_frame,
    .start_copy = test_copier_start,
    .wait_copies = test_copier_wait,
};

/* Adds the band copier to `config` when the suite runs in a copier mode:
 * eager with 2 slots of 5 rows, deferred with 3 slots of 7 rows (bands that
 * do not divide the 24 rows evenly). */
static void apply_band_copier(squid_engine_config_t* config) {
    if (engines_copier_mode == COPIER_OFF) return;
    memset(&test_copier, 0, sizeof(test_copier));
    test_copier.mode = engines_copier_mode;
    config->row_copier = &test_row_copier;
    config->band_buffer = test_band_buffer;
    config->band_rows = engines_copier_mode == COPIER_EAGER ? 5 : 7;
    config->band_slots = engines_copier_mode == COPIER_EAGER ? 2 : 3;
}

static squid_engine_t* create_engine(squid_code_packing_t packing) {
    squid_engine_config_t config = {
        .width = PANEL_WIDTH,
        .height = PANEL_HEIGHT,
        .packing = packing,
        .use_transition_buffer = engines_use_transition_buffer,
    };
    apply_band_copier(&config);
    squid_engine_t* engine = NULL;
    CHECK_EQUAL_INT(SQUID_OK, squid_engine_create(&config, &engine));
    return engine;
}

static void fill_random_image(uint8_t* image) {
    for (int byte_index = 0; byte_index < IMAGE_BYTES; byte_index++) {
        image[byte_index] = (uint8_t)test_random();
    }
}

/* DU shows black and white only: for that mode, rounds the target of every
 * pixel to one of them. With `image_before`, pixels that do not change keep
 * their gray level, as a differential update allows. */
static void round_targets_for_mode(uint8_t* target_image, const uint8_t* image_before, int mode) {
    if (mode != SQUID_MODE_DU) return;
    for (int row = 0; row < PANEL_HEIGHT; row++) {
        uint8_t* target_row = target_image + row * (PANEL_WIDTH / 2);
        const uint8_t* row_before = image_before ? image_before + row * (PANEL_WIDTH / 2) : NULL;
        for (int pixel_index = 0; pixel_index < PANEL_WIDTH; pixel_index++) {
            uint8_t level = squid_level_get(target_row, pixel_index);
            if (row_before && level == squid_level_get(row_before, pixel_index)) continue;
            squid_level_set(target_row, pixel_index, level < 8 ? SQUID_LEVEL_BLACK : SQUID_LEVEL_WHITE);
        }
    }
}

static uint8_t image_level(const uint8_t* image, int row, int pixel_index) {
    return squid_level_get(image + row * (PANEL_WIDTH / 2), pixel_index);
}

static squid_update_request_t make_request(const uint8_t* target_image, int mode) {
    squid_metalio_waveforms_init();
    squid_update_request_t request = {
        .target_image = target_image,
        .waveform = squid_waveform_metalio(),
        .mode = mode,
        .temperature_celsius = 25,
        .area = NULL,
        .flags = 0,
    };
    return request;
}

/* ---- tests ---- */

/*
 * The key property of the planner: merging phases and dropping idle edge
 * phases must not change what the panel sees. Run the same updates with and
 * without planning and compare the simulated panels pixel by pixel.
 */
static void test_planned_update_matches_unplanned_reference(void) {
    const int modes[] = {SQUID_MODE_DU, SQUID_MODE_GC16, SQUID_MODE_GL16};
    for (int mode_index = 0; mode_index < 3; mode_index++) {
        for (int drive_all = 0; drive_all <= 1; drive_all++) {
            static uint8_t first_image[IMAGE_BYTES] __attribute__((aligned(4)));
            static uint8_t second_image[IMAGE_BYTES] __attribute__((aligned(4)));
            fill_random_image(first_image);
            fill_random_image(second_image);
            round_targets_for_mode(first_image, NULL, modes[mode_index]);
            round_targets_for_mode(second_image, NULL, modes[mode_index]);

            squid_sim_panel_t planned_panel;
            squid_sim_panel_t reference_panel;
            squid_sim_panel_init(&planned_panel, PANEL_WIDTH, PANEL_HEIGHT,
                               SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
            squid_sim_panel_init(&reference_panel, PANEL_WIDTH, PANEL_HEIGHT,
                               SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
            squid_engine_t* planned_engine = create_engine(SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
            squid_engine_t* reference_engine = create_engine(SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
            squid_frame_sink_t planned_sink = squid_sim_panel_sink(&planned_panel);
            squid_frame_sink_t reference_sink = squid_sim_panel_sink(&reference_panel);

            squid_update_stats_t planned_stats;
            squid_update_stats_t reference_stats;
            const uint8_t* images[2] = {first_image, second_image};
            for (int step = 0; step < 2; step++) {
                squid_update_request_t request = make_request(images[step], modes[mode_index]);
                request.flags = drive_all ? SQUID_UPDATE_DRIVE_ALL_PIXELS : 0;
                CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(planned_engine, &request, &planned_sink,
                                                          &planned_stats));
                request.flags |= SQUID_UPDATE_NO_PLANNING;
                CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(reference_engine, &request,
                                                          &reference_sink, &reference_stats));
            }
            size_t pixel_count = (size_t)PANEL_WIDTH * PANEL_HEIGHT;
            CHECK(memcmp(planned_panel.reflectance, reference_panel.reflectance,
                         sizeof(float) * pixel_count) == 0);
            CHECK(memcmp(planned_panel.net_drive, reference_panel.net_drive,
                         sizeof(int32_t) * pixel_count) == 0);
            CHECK(planned_stats.frames_rendered <= reference_stats.frames_rendered);
            CHECK(planned_stats.frames_scanned <= reference_stats.frames_scanned);

            squid_engine_destroy(planned_engine);
            squid_engine_destroy(reference_engine);
            squid_sim_panel_free(&planned_panel);
            squid_sim_panel_free(&reference_panel);
        }
    }
}

static void test_differential_update_never_drives_unchanged_pixels(void) {
    squid_engine_t* engine = create_engine(SQUID_PACKING_FIRST_PIXEL_LOW_BITS);
    static uint8_t target_image[IMAGE_BYTES] __attribute__((aligned(4)));
    memset(target_image, 0xFF, sizeof(target_image)); /* all white, like the glass */
    squid_level_set(target_image + 5 * (PANEL_WIDTH / 2), 10, SQUID_LEVEL_BLACK);
    squid_level_set(target_image + 17 * (PANEL_WIDTH / 2), 33, 7);

    recording_sink_t recorder;
    recording_sink_reset(&recorder, SQUID_PACKING_FIRST_PIXEL_LOW_BITS);
    squid_frame_sink_t sink = recording_sink(&recorder);
    squid_update_request_t request = make_request(target_image, SQUID_MODE_GC16);
    squid_update_stats_t stats;
    CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(engine, &request, &sink, &stats));

    int driven_pixel_count = 0;
    for (int row = 0; row < PANEL_HEIGHT; row++) {
        for (int pixel_index = 0; pixel_index < PANEL_WIDTH; pixel_index++) {
            if (recorder.pixel_was_driven[row][pixel_index]) driven_pixel_count++;
        }
    }
    CHECK_EQUAL_INT(2, driven_pixel_count);
    CHECK(recorder.pixel_was_driven[5][10]);
    CHECK(recorder.pixel_was_driven[17][33]);
    CHECK_EQUAL_INT(2, stats.dirty_rows);
    CHECK(recorder.zero_rows_share_one_pointer);
    CHECK(stats.rows_sent_as_zero >= (PANEL_HEIGHT - 2) * stats.frames_rendered);
    squid_engine_destroy(engine);
}

static void test_drive_all_pixels_drives_unchanged_pixels_too(void) {
    squid_engine_t* engine = create_engine(SQUID_PACKING_FIRST_PIXEL_LOW_BITS);
    static uint8_t target_image[IMAGE_BYTES] __attribute__((aligned(4)));
    memset(target_image, 0xFF, sizeof(target_image)); /* same as the glass */

    recording_sink_t recorder;
    recording_sink_reset(&recorder, SQUID_PACKING_FIRST_PIXEL_LOW_BITS);
    squid_frame_sink_t sink = recording_sink(&recorder);
    squid_update_request_t request = make_request(target_image, SQUID_MODE_GC16);
    request.flags = SQUID_UPDATE_DRIVE_ALL_PIXELS;
    CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(engine, &request, &sink, NULL));

    /* GC16 flashes white -> white pixels, so every pixel must have been driven. */
    bool every_pixel_driven = true;
    for (int row = 0; row < PANEL_HEIGHT; row++) {
        for (int pixel_index = 0; pixel_index < PANEL_WIDTH; pixel_index++) {
            if (!recorder.pixel_was_driven[row][pixel_index]) every_pixel_driven = false;
        }
    }
    CHECK(every_pixel_driven);
    squid_engine_destroy(engine);
}

static void test_area_limits_driving_and_glass_state(void) {
    squid_engine_t* engine = create_engine(SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
    static uint8_t target_image[IMAGE_BYTES] __attribute__((aligned(4)));
    memset(target_image, 0x00, sizeof(target_image)); /* all black: every pixel differs */

    recording_sink_t recorder;
    recording_sink_reset(&recorder, SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
    squid_frame_sink_t sink = recording_sink(&recorder);
    squid_rect_t area = {.left = 9, .top = 4, .width = 10, .height = 3}; /* widens to x 8..24 */
    squid_update_request_t request = make_request(target_image, SQUID_MODE_DU);
    request.area = &area;
    CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(engine, &request, &sink, NULL));

    const uint8_t* glass_state = squid_engine_glass_state(engine);
    int wrong_pixels = 0;
    for (int row = 0; row < PANEL_HEIGHT; row++) {
        for (int pixel_index = 0; pixel_index < PANEL_WIDTH; pixel_index++) {
            bool inside = row >= 4 && row < 7 && pixel_index >= 8 && pixel_index < 24;
            if (recorder.pixel_was_driven[row][pixel_index] != inside) wrong_pixels++;
            uint8_t expected_level = inside ? SQUID_LEVEL_BLACK : SQUID_LEVEL_WHITE;
            if (image_level(glass_state, row, pixel_index) != expected_level) wrong_pixels++;
        }
    }
    CHECK_EQUAL_INT(0, wrong_pixels);
    squid_engine_destroy(engine);
}

/* An area may reach past the panel, by any amount. */
static void test_area_past_the_panel_is_cut_off(void) {
    static uint8_t target_image[IMAGE_BYTES] __attribute__((aligned(4)));
    memset(target_image, 0x00, sizeof(target_image));
    squid_engine_t* engine = create_engine(SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
    recording_sink_t recorder;
    recording_sink_reset(&recorder, SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
    squid_frame_sink_t sink = recording_sink(&recorder);
    squid_rect_t area = {.left = 8, .top = 4, .width = INT_MAX, .height = INT_MAX};
    squid_update_request_t request = make_request(target_image, SQUID_MODE_DU);
    request.area = &area;
    CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(engine, &request, &sink, NULL));
    int wrong_pixels = 0;
    for (int row = 0; row < PANEL_HEIGHT; row++) {
        for (int pixel_index = 0; pixel_index < PANEL_WIDTH; pixel_index++) {
            bool inside = row >= 4 && pixel_index >= 8;
            if (recorder.pixel_was_driven[row][pixel_index] != inside) wrong_pixels++;
        }
    }
    CHECK_EQUAL_INT(0, wrong_pixels);
    squid_engine_destroy(engine);
}

static void test_no_change_scans_nothing(void) {
    squid_engine_t* engine = create_engine(SQUID_PACKING_FIRST_PIXEL_LOW_BITS);
    static uint8_t target_image[IMAGE_BYTES] __attribute__((aligned(4)));
    memset(target_image, 0xFF, sizeof(target_image));
    recording_sink_t recorder;
    recording_sink_reset(&recorder, SQUID_PACKING_FIRST_PIXEL_LOW_BITS);
    squid_frame_sink_t sink = recording_sink(&recorder);
    squid_update_request_t request = make_request(target_image, SQUID_MODE_GL16);
    squid_update_stats_t stats;
    CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(engine, &request, &sink, &stats));
    CHECK_EQUAL_INT(0, recorder.frames_received);
    CHECK_EQUAL_INT(0, stats.frames_scanned);
    squid_engine_destroy(engine);
}

static void test_sink_failure_leaves_glass_state_unchanged(void) {
    squid_engine_t* engine = create_engine(SQUID_PACKING_FIRST_PIXEL_LOW_BITS);
    /* A random target gives many transitions and so several planned runs.
     * (A plain white-to-black change plans to a single frame in Metalio GC16:
     * 17 identical black pushes between idle phases.) */
    static uint8_t target_image[IMAGE_BYTES] __attribute__((aligned(4)));
    fill_random_image(target_image);
    recording_sink_t recorder;
    recording_sink_reset(&recorder, SQUID_PACKING_FIRST_PIXEL_LOW_BITS);
    recorder.fail_on_frame = 2;
    squid_frame_sink_t sink = recording_sink(&recorder);
    squid_update_request_t request = make_request(target_image, SQUID_MODE_GC16);
    squid_update_stats_t stats;
    memset(&stats, 0xA5, sizeof(stats));
    CHECK_EQUAL_INT(SQUID_ERR_SINK, squid_engine_update(engine, &request, &sink, &stats));
    /* The stats say how far it got: the first run was scanned, the second
     * refused, then the discharge frame went out all the same. */
    CHECK_EQUAL_INT(1, stats.frames_rendered);
    CHECK(stats.frames_scanned > 0);
    CHECK_EQUAL_INT(recorder.scans_received, stats.frames_scanned);
    CHECK_EQUAL_INT(3, recorder.frames_received);
    CHECK_EQUAL_INT(SQUID_ENGINE_DISCHARGE_FRAMES, stats.discharge_frames);
    CHECK(recorder.last_frame_was_all_hold);
    const uint8_t* glass_state = squid_engine_glass_state(engine);
    bool glass_still_white = true;
    for (int byte_index = 0; byte_index < IMAGE_BYTES; byte_index++) {
        if (glass_state[byte_index] != 0xFF) glass_still_white = false;
    }
    CHECK(glass_still_white);
    squid_engine_destroy(engine);
}

/* A table with per-phase times is refused before anything is scanned. */
static void test_tables_with_phase_times_are_refused(void) {
    squid_engine_t* engine = create_engine(SQUID_PACKING_FIRST_PIXEL_LOW_BITS);
    static test_waveform_t timed_waveform;
    test_waveform_init(&timed_waveform, SQUID_MODE_GC16, 1, 4);
    for (int phase = 0; phase < 4; phase++) test_waveform_set_toward_target(&timed_waveform, 0, phase);
    static const int phase_times[4] = {50, 120, 1200, 10};
    timed_waveform.phases[0].phase_times = phase_times;
    static uint8_t target_image[IMAGE_BYTES] __attribute__((aligned(4)));
    fill_random_image(target_image);
    squid_update_request_t request = make_request(target_image, SQUID_MODE_GC16);
    request.waveform = test_waveform_get(&timed_waveform);
    request.temperature_celsius = 2;
    recording_sink_t recorder;
    recording_sink_reset(&recorder, SQUID_PACKING_FIRST_PIXEL_LOW_BITS);
    squid_frame_sink_t sink = recording_sink(&recorder);
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_engine_update(engine, &request, &sink, NULL));
    CHECK_EQUAL_INT(0, recorder.frames_received);
    /* The same table without the times is accepted. */
    timed_waveform.phases[0].phase_times = NULL;
    CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(engine, &request, &sink, NULL));
    CHECK(recorder.frames_received > 0);
    squid_engine_destroy(engine);
}

static void test_du_moves_pixels_toward_their_targets(void) {
    squid_engine_t* engine = create_engine(SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
    squid_sim_panel_t panel;
    squid_sim_panel_init(&panel, PANEL_WIDTH, PANEL_HEIGHT, SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
    static uint8_t target_image[IMAGE_BYTES] __attribute__((aligned(4)));
    memset(target_image, 0xFF, sizeof(target_image));
    for (int row = 0; row < PANEL_HEIGHT; row++) { /* left half black */
        memset(target_image + row * (PANEL_WIDTH / 2), 0x00, PANEL_WIDTH / 4);
    }
    squid_frame_sink_t sink = squid_sim_panel_sink(&panel);
    squid_update_request_t request = make_request(target_image, SQUID_MODE_DU);
    CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(engine, &request, &sink, NULL));
    float left_reflectance = panel.reflectance[3 * PANEL_WIDTH + 2];
    float right_reflectance = panel.reflectance[3 * PANEL_WIDTH + PANEL_WIDTH - 2];
    printf("    DU white->black: reflectance %.3f (unchanged half %.3f)\n", (double)left_reflectance,
           (double)right_reflectance);
    CHECK(left_reflectance < 0.5f);
    CHECK(right_reflectance == 1.0f);
    squid_sim_panel_free(&panel);
    squid_engine_destroy(engine);
}

/* One update of an engine whose glass shows `glass_level` everywhere, with
 * one pixel's target set to `target_level`. Checks that a refused update
 * scans nothing and leaves the glass state alone. */
static void check_one_pixel_update(const squid_waveform_t* waveform, int mode, unsigned flags,
                                   uint8_t glass_level, uint8_t target_level, squid_err_t expected) {
    squid_engine_t* engine = create_engine(SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
    squid_engine_fill_glass_state(engine, glass_level);
    static uint8_t target_image[IMAGE_BYTES] __attribute__((aligned(4)));
    memcpy(target_image, squid_engine_glass_state(engine), IMAGE_BYTES);
    squid_level_set(target_image + 6 * (PANEL_WIDTH / 2), 21, target_level);

    recording_sink_t recorder;
    recording_sink_reset(&recorder, SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
    squid_frame_sink_t sink = recording_sink(&recorder);
    squid_update_request_t request = make_request(target_image, mode);
    request.waveform = waveform;
    request.flags = flags;
    squid_update_stats_t stats;
    CHECK_EQUAL_INT(expected, squid_engine_update(engine, &request, &sink, &stats));
    bool updated = expected == SQUID_OK;
    CHECK_EQUAL_INT(updated ? target_level : glass_level, image_level(squid_engine_glass_state(engine), 6, 21));
    CHECK((recorder.frames_received > 0) == updated);
    CHECK_EQUAL_INT(recorder.scans_received, stats.frames_scanned);
    squid_engine_destroy(engine);
}

/* An update the table cannot carry out is refused before anything is scanned. */
static void test_unreachable_targets_are_refused(void) {
    squid_metalio_waveforms_init();
    const squid_waveform_t* metalio = squid_waveform_metalio();
    const unsigned at_once = SQUID_UPDATE_START_ALL_TRANSITIONS_AT_ONCE;
    /* DU: black and white from any level, but no gray, driven by the table or not. */
    check_one_pixel_update(metalio, SQUID_MODE_DU, 0, 9, SQUID_LEVEL_BLACK, SQUID_OK);
    check_one_pixel_update(metalio, SQUID_MODE_DU, 0, 9, SQUID_LEVEL_WHITE, SQUID_OK);
    for (uint8_t gray = 1; gray < SQUID_LEVEL_WHITE; gray++) {
        check_one_pixel_update(metalio, SQUID_MODE_DU, 0, SQUID_LEVEL_WHITE, gray, SQUID_ERR_NOT_FOUND);
        check_one_pixel_update(metalio, SQUID_MODE_DU, at_once, SQUID_LEVEL_BLACK, gray, SQUID_ERR_NOT_FOUND);
        check_one_pixel_update(metalio, SQUID_MODE_GC16, 0, SQUID_LEVEL_WHITE, gray, SQUID_OK);
    }
    /* Any mode: a level change the table leaves undriven. */
    test_waveform_t table;
    test_waveform_init(&table, SQUID_MODE_GC16, 1, 4);
    test_waveform_set(&table, 0, 1, 15, 3, SQUID_DRIVE_TOWARD_BLACK);
    check_one_pixel_update(test_waveform_get(&table), SQUID_MODE_GC16, 0, 15, 3, SQUID_OK);
    check_one_pixel_update(test_waveform_get(&table), SQUID_MODE_GC16, 0, 15, 4, SQUID_ERR_NOT_FOUND);
    /* Unchanged pixels need no drive, even when every pixel is asked for. */
    check_one_pixel_update(test_waveform_get(&table), SQUID_MODE_GC16, SQUID_UPDATE_DRIVE_ALL_PIXELS, 15, 3,
                           SQUID_OK);
}


/* ---- oracle: every frame checked against the waveform table directly ---- */

/*
 * With SQUID_UPDATE_NO_PLANNING, frame k is phase k. This sink computes what
 * every pixel's code must be, straight from squid_waveform_drive_code(), and
 * counts disagreements.
 */
typedef struct {
    const squid_waveform_phases_t* phases;
    const uint8_t* target_image;
    const uint8_t* glass_before; /* copy of the glass state before the update */
    squid_rect_t widened_area;     /* the area after 8-pixel widening */
    bool drive_all_pixels;
    squid_code_packing_t packing;
    int frame_index;
    long wrong_codes;
} oracle_sink_t;

static squid_err_t oracle_scan_frame(void* context, const uint8_t* const* drive_rows, int row_count,
                                   int repeat_count) {
    oracle_sink_t* oracle = context;
    for (int repeat = 0; repeat < repeat_count; repeat++) {
        int phase_index = oracle->frame_index++;
        for (int row = 0; row < row_count; row++) {
            for (int pixel_index = 0; pixel_index < PANEL_WIDTH; pixel_index++) {
                uint8_t target_level = image_level(oracle->target_image, row, pixel_index);
                uint8_t current_level = image_level(oracle->glass_before, row, pixel_index);
                const squid_rect_t* area = &oracle->widened_area;
                bool inside = row >= area->top && row < area->top + area->height &&
                              pixel_index >= area->left && pixel_index < area->left + area->width;
                bool driven = inside && (oracle->drive_all_pixels || target_level != current_level);
                /* Frames past the table are the discharge frames: all hold. */
                bool past_table = phase_index >= squid_waveform_phase_count(oracle->phases);
                uint8_t expected = driven && !past_table ? squid_waveform_drive_code(oracle->phases, phase_index,
                                                                    current_level, target_level)
                                          : SQUID_DRIVE_HOLD;
                if (squid_drive_code_get(drive_rows[row], pixel_index, oracle->packing) != expected) {
                    oracle->wrong_codes++;
                }
            }
        }
    }
    return SQUID_OK;
}

static void test_every_frame_matches_waveform_table(void) {
    const int modes[] = {SQUID_MODE_DU, SQUID_MODE_GC16, SQUID_MODE_GL16};
    for (int trial = 0; trial < 12; trial++) {
        squid_code_packing_t packing =
            (trial & 1) ? SQUID_PACKING_FIRST_PIXEL_HIGH_BITS : SQUID_PACKING_FIRST_PIXEL_LOW_BITS;
        squid_engine_t* engine = create_engine(packing);
        static uint8_t first_image[IMAGE_BYTES] __attribute__((aligned(4)));
        static uint8_t target_image[IMAGE_BYTES] __attribute__((aligned(4)));
        static uint8_t glass_before[IMAGE_BYTES];
        fill_random_image(first_image);
        memcpy(squid_engine_glass_state(engine), first_image, IMAGE_BYTES);
        memcpy(target_image, first_image, IMAGE_BYTES);
        for (int pixel = 0; pixel < PANEL_WIDTH * PANEL_HEIGHT; pixel += 1 + (int)(test_random() % 9)) {
            squid_level_set(target_image + (pixel / PANEL_WIDTH) * (PANEL_WIDTH / 2),
                          pixel % PANEL_WIDTH, (uint8_t)(test_random() & 15));
        }
        bool drive_all_pixels = trial % 3 == 0;
        round_targets_for_mode(target_image, drive_all_pixels ? NULL : first_image, modes[(trial + trial / 3) % 3]);
        memcpy(glass_before, first_image, IMAGE_BYTES);

        squid_rect_t area = {.left = (int)(test_random() % 40), .top = (int)(test_random() % 12),
                           .width = 1 + (int)(test_random() % 30), .height = 1 + (int)(test_random() % 12)};
        int widened_left = area.left / 8 * 8;
        int widened_right = (area.left + area.width + 7) / 8 * 8;
        if (widened_right > PANEL_WIDTH) widened_right = PANEL_WIDTH;
        int clamped_bottom = area.top + area.height > PANEL_HEIGHT ? PANEL_HEIGHT : area.top + area.height;

        oracle_sink_t oracle = {
            .target_image = target_image,
            .glass_before = glass_before,
            .widened_area = {widened_left, area.top, widened_right - widened_left, clamped_bottom - area.top},
            .drive_all_pixels = drive_all_pixels,
            .packing = packing,
        };
        squid_update_request_t request = make_request(target_image, modes[(trial + trial / 3) % 3]);
        oracle.phases = squid_waveform_find_phases(request.waveform, request.mode, 25);
        request.area = (trial % 4 == 0) ? NULL : &area;
        if (!request.area) oracle.widened_area = (squid_rect_t){0, 0, PANEL_WIDTH, PANEL_HEIGHT};
        request.flags = SQUID_UPDATE_NO_PLANNING | (oracle.drive_all_pixels ? SQUID_UPDATE_DRIVE_ALL_PIXELS : 0);
        squid_frame_sink_t sink = {.context = &oracle, .scan_frame = oracle_scan_frame};
        CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(engine, &request, &sink, NULL));
        CHECK_EQUAL_INT(0, oracle.wrong_codes);
        /* Every phase was scanned, then the discharge frames (unless no pixel
         * needed driving at all). */
        CHECK(oracle.frame_index == 0 ||
              oracle.frame_index == squid_waveform_phase_count(oracle.phases) + SQUID_ENGINE_DISCHARGE_FRAMES);
        squid_engine_destroy(engine);
    }
}

/* ---- start all transitions at once ---- */

#define MAX_RECORDED_FRAMES 80

/* Records every pixel's code in every frame. */
typedef struct {
    squid_code_packing_t packing;
    int frame_count;
    uint8_t codes[MAX_RECORDED_FRAMES][PANEL_HEIGHT][PANEL_WIDTH];
} code_recorder_t;

static squid_err_t code_recorder_scan_frame(void* context, const uint8_t* const* drive_rows, int row_count,
                                          int repeat_count) {
    code_recorder_t* recorder = context;
    for (int repeat = 0; repeat < repeat_count; repeat++) {
        if (recorder->frame_count >= MAX_RECORDED_FRAMES) return SQUID_ERR_SINK;
        for (int row = 0; row < row_count; row++) {
            for (int pixel_index = 0; pixel_index < PANEL_WIDTH; pixel_index++) {
                recorder->codes[recorder->frame_count][row][pixel_index] =
                    squid_drive_code_get(drive_rows[row], pixel_index, recorder->packing);
            }
        }
        recorder->frame_count++;
    }
    return SQUID_OK;
}

/* Each changed pixel gets its table sequence from the first push on, starting
 * in frame 0; unchanged pixels get nothing; the update is no longer than the
 * table and ends with the table's trailing holds plus the discharge frame. */
static void test_start_all_transitions_at_once_keeps_each_sequence(void) {
    const int modes[] = {SQUID_MODE_GC16, SQUID_MODE_GL16, SQUID_MODE_DU};
    for (int trial = 0; trial < 9; trial++) {
        squid_code_packing_t packing =
            (trial & 1) ? SQUID_PACKING_FIRST_PIXEL_HIGH_BITS : SQUID_PACKING_FIRST_PIXEL_LOW_BITS;
        squid_engine_t* engine = create_engine(packing);
        static uint8_t first_image[IMAGE_BYTES] __attribute__((aligned(4)));
        static uint8_t target_image[IMAGE_BYTES] __attribute__((aligned(4)));
        fill_random_image(first_image);
        memcpy(squid_engine_glass_state(engine), first_image, IMAGE_BYTES);
        memcpy(target_image, first_image, IMAGE_BYTES);
        /* Mostly black/white text-like changes, some greys. */
        for (int pixel = 0; pixel < PANEL_WIDTH * PANEL_HEIGHT; pixel += 1 + (int)(test_random() % 5)) {
            uint32_t pick = test_random() % 4;
            uint8_t level = pick == 0 ? 0 : pick == 1 ? 15 : (uint8_t)(test_random() & 15);
            squid_level_set(target_image + (pixel / PANEL_WIDTH) * (PANEL_WIDTH / 2), pixel % PANEL_WIDTH, level);
        }
        round_targets_for_mode(target_image, first_image, modes[trial % 3]);

        static code_recorder_t recorder;
        memset(&recorder, 0, sizeof(recorder));
        recorder.packing = packing;
        squid_update_request_t request = make_request(target_image, modes[trial % 3]);
        request.flags = SQUID_UPDATE_START_ALL_TRANSITIONS_AT_ONCE;
        const squid_waveform_phases_t* source = squid_waveform_find_phases(request.waveform, request.mode, 25);
        int source_phases = squid_waveform_phase_count(source);
        squid_frame_sink_t sink = {.context = &recorder, .scan_frame = code_recorder_scan_frame};
        squid_update_stats_t stats;
        CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(engine, &request, &sink, &stats));
        CHECK(stats.rescheduled_phases > 0 && stats.rescheduled_phases <= source_phases);
        CHECK_EQUAL_INT(stats.rescheduled_phases + SQUID_ENGINE_DISCHARGE_FRAMES, recorder.frame_count);

        long wrong = 0;
        int latest_source_last_push = -1;
        for (int row = 0; row < PANEL_HEIGHT; row++) {
            for (int pixel_index = 0; pixel_index < PANEL_WIDTH; pixel_index++) {
                uint8_t target_level = image_level(target_image, row, pixel_index);
                uint8_t current_level = image_level(first_image, row, pixel_index);
                int first_push = -1;
                for (int phase = 0; phase < source_phases; phase++) {
                    uint8_t code = squid_waveform_drive_code(source, phase, current_level, target_level);
                    if (code == SQUID_DRIVE_HOLD) continue;
                    if (first_push < 0) first_push = phase;
                    if (target_level != current_level && phase > latest_source_last_push) {
                        latest_source_last_push = phase;
                    }
                }
                for (int frame = 0; frame < recorder.frame_count; frame++) {
                    uint8_t expected = SQUID_DRIVE_HOLD;
                    if (target_level != current_level && first_push >= 0 && first_push + frame < source_phases) {
                        expected = squid_waveform_drive_code(source, first_push + frame, current_level, target_level);
                    }
                    if (recorder.codes[frame][row][pixel_index] != expected) wrong++;
                }
            }
        }
        CHECK_EQUAL_INT(0, wrong);
        /* The table's trailing holds after the latest push are kept. */
        int longest = 0;
        for (int frame = 0; frame < recorder.frame_count; frame++) {
            for (int row = 0; row < PANEL_HEIGHT; row++) {
                for (int pixel_index = 0; pixel_index < PANEL_WIDTH; pixel_index++) {
                    if (recorder.codes[frame][row][pixel_index] != SQUID_DRIVE_HOLD) longest = frame + 1;
                }
            }
        }
        CHECK_EQUAL_INT(source_phases - 1 - latest_source_last_push, stats.rescheduled_phases - longest);
        squid_engine_destroy(engine);
    }
}

static void test_rejects_unaligned_target_image(void) {
    squid_engine_t* engine = create_engine(SQUID_PACKING_FIRST_PIXEL_LOW_BITS);
    static uint8_t buffer[IMAGE_BYTES + 4] __attribute__((aligned(4)));
    squid_update_request_t request = make_request(buffer + 1, SQUID_MODE_DU);
    recording_sink_t recorder;
    recording_sink_reset(&recorder, SQUID_PACKING_FIRST_PIXEL_LOW_BITS);
    squid_frame_sink_t sink = recording_sink(&recorder);
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_engine_update(engine, &request, &sink, NULL));
    squid_engine_destroy(engine);
}

static void test_rejects_bad_configuration(void) {
    squid_engine_config_t config = {.width = 60, .height = 10};
    squid_engine_t* engine = NULL;
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_engine_create(&config, &engine)); /* width not a multiple of 8 */
    CHECK(engine == NULL);
}

/* ---- queueing sink: frames are only "scanned" when the engine waits ---- */

#define QUEUE_MAX_CALLS 128
#define DRIVE_ROW_BYTES (PANEL_WIDTH / 4)
#define FRAME_BYTES (DRIVE_ROW_BYTES * PANEL_HEIGHT)

/*
 * Keeps every queued call unscanned for as long as the contract allows (until
 * wait_until_pending or finish asks), the worst case for buffer reuse. When a
 * call is scanned, its rows are compared with a copy taken when it was
 * queued: a difference means the engine rewrote a buffer still in the queue.
 * Scanned frames are appended to `log` in order, one copy per repeat.
 */
typedef struct {
    const uint8_t* rows[QUEUE_MAX_CALLS][PANEL_HEIGHT];
    uint8_t queued_copy[QUEUE_MAX_CALLS][FRAME_BYTES];
    int repeats[QUEUE_MAX_CALLS];
    int calls_queued;
    int calls_scanned;
    int finish_calls;
    long rows_changed_while_queued;
    uint8_t log[512][FRAME_BYTES];
    int logged_frames;
} queueing_sink_t;

static void copy_frame(const uint8_t* const* rows, uint8_t* frame) {
    for (int row = 0; row < PANEL_HEIGHT; row++) {
        memcpy(frame + row * DRIVE_ROW_BYTES, rows[row], DRIVE_ROW_BYTES);
    }
}

static void queueing_sink_scan_one(queueing_sink_t* queue) {
    int call = queue->calls_scanned++;
    uint8_t now[FRAME_BYTES];
    copy_frame(queue->rows[call], now);
    if (memcmp(now, queue->queued_copy[call], FRAME_BYTES) != 0) queue->rows_changed_while_queued++;
    for (int repeat = 0; repeat < queue->repeats[call] && queue->logged_frames < 512; repeat++) {
        memcpy(queue->log[queue->logged_frames++], now, FRAME_BYTES);
    }
}

static squid_err_t queueing_sink_scan_frame(void* context, const uint8_t* const* drive_rows,
                                          int row_count, int repeat_count) {
    queueing_sink_t* queue = context;
    CHECK_EQUAL_INT(PANEL_HEIGHT, row_count);
    if (queue->calls_queued >= QUEUE_MAX_CALLS) return SQUID_ERR_SINK;
    int call = queue->calls_queued++;
    memcpy(queue->rows[call], drive_rows, sizeof(queue->rows[call])); /* table only read now */
    copy_frame(drive_rows, queue->queued_copy[call]);
    queue->repeats[call] = repeat_count;
    return SQUID_OK;
}

static squid_err_t queueing_sink_wait(void* context, int pending_calls_allowed) {
    queueing_sink_t* queue = context;
    while (queue->calls_queued - queue->calls_scanned > pending_calls_allowed) {
        queueing_sink_scan_one(queue);
    }
    return SQUID_OK;
}

static squid_err_t queueing_sink_finish(void* context) {
    queueing_sink_t* queue = context;
    queue->finish_calls++;
    return queueing_sink_wait(context, 0);
}

/* Synchronous sink writing the same log format, as the reference. */
static squid_err_t logging_sink_scan_frame(void* context, const uint8_t* const* drive_rows,
                                         int row_count, int repeat_count) {
    queueing_sink_t* log = context;
    (void)row_count;
    for (int repeat = 0; repeat < repeat_count && log->logged_frames < 512; repeat++) {
        copy_frame(drive_rows, log->log[log->logged_frames++]);
    }
    return SQUID_OK;
}

/*
 * With a queueing sink and 1..3 frame buffers, the frames scanned are exactly
 * those a synchronous sink receives, and no queued frame is overwritten
 * before it is scanned.
 */
static void test_queueing_sink_gets_same_frames_without_overwrites(void) {
    static queueing_sink_t queued;
    static queueing_sink_t reference;
    static uint8_t first_image[IMAGE_BYTES] __attribute__((aligned(4)));
    static uint8_t target_image[IMAGE_BYTES] __attribute__((aligned(4)));
    const int modes[] = {SQUID_MODE_GC16, SQUID_MODE_DU, SQUID_MODE_GL16};
    for (int trial = 0; trial < 9; trial++) {
        int buffer_count = 1 + trial % 3;
        fill_random_image(first_image);
        fill_random_image(target_image);
        round_targets_for_mode(target_image, first_image, modes[trial / 3]);
        squid_update_request_t request = make_request(target_image, modes[trial / 3]);

        squid_engine_config_t config = {
            .width = PANEL_WIDTH,
            .height = PANEL_HEIGHT,
            .packing = SQUID_PACKING_FIRST_PIXEL_HIGH_BITS,
            .use_transition_buffer = engines_use_transition_buffer,
            .frame_buffer_count = buffer_count,
        };
        apply_band_copier(&config);
        squid_engine_t* queued_engine = NULL;
        squid_engine_t* reference_engine = NULL;
        CHECK_EQUAL_INT(SQUID_OK, squid_engine_create(&config, &queued_engine));
        config.frame_buffer_count = 1;
        CHECK_EQUAL_INT(SQUID_OK, squid_engine_create(&config, &reference_engine));
        memcpy(squid_engine_glass_state(queued_engine), first_image, IMAGE_BYTES);
        memcpy(squid_engine_glass_state(reference_engine), first_image, IMAGE_BYTES);

        memset(&queued, 0, sizeof(queued));
        memset(&reference, 0, sizeof(reference));
        squid_frame_sink_t queue_sink = {.context = &queued,
                             .scan_frame = queueing_sink_scan_frame,
                             .wait_until_pending = queueing_sink_wait,
                             .finish = queueing_sink_finish};
        squid_frame_sink_t reference_sink = {.context = &reference, .scan_frame = logging_sink_scan_frame};
        CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(queued_engine, &request, &queue_sink, NULL));
        CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(reference_engine, &request, &reference_sink, NULL));

        CHECK_EQUAL_INT(1, queued.finish_calls);
        CHECK_EQUAL_INT(queued.calls_queued, queued.calls_scanned);
        CHECK_EQUAL_INT(0, queued.rows_changed_while_queued);
        CHECK(queued.logged_frames > 0);
        CHECK_EQUAL_INT(reference.logged_frames, queued.logged_frames);
        CHECK(memcmp(reference.log, queued.log, (size_t)queued.logged_frames * FRAME_BYTES) == 0);
        squid_engine_destroy(queued_engine);
        squid_engine_destroy(reference_engine);
    }
}

/* A failing queueing sink still gets finish, so the hardware stops. */
static void test_queueing_sink_is_finished_after_a_failure(void) {
    static queueing_sink_t queued;
    static uint8_t target_image[IMAGE_BYTES] __attribute__((aligned(4)));
    memset(&queued, 0, sizeof(queued));
    queued.calls_queued = QUEUE_MAX_CALLS; /* the first scan_frame fails */
    queued.calls_scanned = QUEUE_MAX_CALLS;
    fill_random_image(target_image);
    squid_engine_t* engine = create_engine(SQUID_PACKING_FIRST_PIXEL_LOW_BITS);
    squid_update_request_t request = make_request(target_image, SQUID_MODE_GC16);
    squid_frame_sink_t sink = {.context = &queued,
                             .scan_frame = queueing_sink_scan_frame,
                             .wait_until_pending = queueing_sink_wait,
                             .finish = queueing_sink_finish};
    CHECK_EQUAL_INT(SQUID_ERR_SINK, squid_engine_update(engine, &request, &sink, NULL));
    CHECK_EQUAL_INT(1, queued.finish_calls);
    squid_engine_destroy(engine);
}

/*
 * With a band copier: a failing copy ends the update with SQUID_ERR_IO, leaves
 * the glass state unchanged, and every copy started has completed by then.
 */
static void test_copier_failure_leaves_glass_state_unchanged(void) {
    if (engines_copier_mode == COPIER_OFF) return;
    static uint8_t first_image[IMAGE_BYTES] __attribute__((aligned(4)));
    static uint8_t target_image[IMAGE_BYTES] __attribute__((aligned(4)));
    for (int fail_at = 1; fail_at <= 6; fail_at++) {
        fill_random_image(first_image);
        fill_random_image(target_image);
        squid_engine_t* engine = create_engine(SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
        memcpy(squid_engine_glass_state(engine), first_image, IMAGE_BYTES);
        test_copier.fail_at_start = fail_at;
        squid_update_request_t request = make_request(target_image, SQUID_MODE_GC16);
        static recording_sink_t recorder;
        memset(&recorder, 0, sizeof(recorder));
        squid_frame_sink_t sink = recording_sink(&recorder);
        squid_update_stats_t stats;
        CHECK_EQUAL_INT(SQUID_ERR_IO, squid_engine_update(engine, &request, &sink, &stats));
        CHECK(memcmp(squid_engine_glass_state(engine), first_image, IMAGE_BYTES) == 0);
        CHECK_EQUAL_INT((int)test_copier.started, (int)test_copier.completed);
        /* Once a drive frame went out, the update still ends at 0 V. */
        if (stats.frames_rendered > 0) {
            CHECK_EQUAL_INT(stats.frames_rendered + 1, recorder.frames_received);
            CHECK(recorder.last_frame_was_all_hold);
        } else {
            CHECK_EQUAL_INT(0, recorder.frames_received);
        }
        squid_engine_destroy(engine);
    }
}

/* With a band copier, no more copies are ever in flight than there are slots. */
static void test_copier_never_overfills_the_ring(void) {
    if (engines_copier_mode == COPIER_OFF) return;
    static uint8_t target_image[IMAGE_BYTES] __attribute__((aligned(4)));
    fill_random_image(target_image);
    squid_engine_t* engine = create_engine(SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
    squid_update_request_t request = make_request(target_image, SQUID_MODE_GC16);
    static recording_sink_t recorder;
    memset(&recorder, 0, sizeof(recorder));
    squid_frame_sink_t sink = recording_sink(&recorder);
    squid_update_stats_t stats;
    CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(engine, &request, &sink, &stats));
    CHECK(stats.band_copies > 0);
    CHECK(test_copier.max_outstanding >= 1);
    CHECK(test_copier.max_outstanding <= (engines_copier_mode == COPIER_EAGER ? 2 : 3));
    squid_engine_destroy(engine);
}

/*
 * A one-row target (SQUID_UPDATE_TARGET_IS_ONE_ROW) must drive the panel exactly
 * as the full image with that row repeated: same simulated panel, same glass
 * state, same frame counts. Uniform targets (white for a clearing pass, a mid
 * grey) from a random start, differential and drive-all, whole panel and an
 * area.
 */
static void test_one_row_target_matches_full_image(void) {
    const uint8_t levels[] = {15, 7};
    const squid_rect_t area = {.left = 8, .top = 5, .width = 40, .height = 11};
    for (int level_index = 0; level_index < 2; level_index++) {
        for (int variant = 0; variant < 4; variant++) {
            bool drive_all = (variant & 1) != 0;
            bool use_area = (variant & 2) != 0;
            static uint8_t start_image[IMAGE_BYTES] __attribute__((aligned(16)));
            static uint8_t full_target[IMAGE_BYTES] __attribute__((aligned(16)));
            static uint8_t one_row_target[PANEL_WIDTH / 2] __attribute__((aligned(16)));
            fill_random_image(start_image);
            uint8_t pixel_pair = (uint8_t)(levels[level_index] | (levels[level_index] << 4));
            memset(full_target, pixel_pair, sizeof(full_target));
            memset(one_row_target, pixel_pair, sizeof(one_row_target));

            squid_sim_panel_t full_panel;
            squid_sim_panel_t row_panel;
            squid_sim_panel_init(&full_panel, PANEL_WIDTH, PANEL_HEIGHT, SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
            squid_sim_panel_init(&row_panel, PANEL_WIDTH, PANEL_HEIGHT, SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
            squid_engine_t* full_engine = create_engine(SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
            squid_engine_t* row_engine = create_engine(SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
            squid_frame_sink_t full_sink = squid_sim_panel_sink(&full_panel);
            squid_frame_sink_t row_sink = squid_sim_panel_sink(&row_panel);

            /* Same random start on both. */
            squid_update_request_t start = make_request(start_image, SQUID_MODE_GC16);
            CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(full_engine, &start, &full_sink, NULL));
            CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(row_engine, &start, &row_sink, NULL));

            squid_update_request_t request = make_request(full_target, SQUID_MODE_GC16);
            request.flags = drive_all ? SQUID_UPDATE_DRIVE_ALL_PIXELS : 0;
            request.area = use_area ? &area : NULL;
            squid_update_stats_t full_stats;
            squid_update_stats_t row_stats;
            CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(full_engine, &request, &full_sink, &full_stats));
            request.target_image = one_row_target;
            request.flags |= SQUID_UPDATE_TARGET_IS_ONE_ROW;
            CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(row_engine, &request, &row_sink, &row_stats));

            size_t pixel_count = (size_t)PANEL_WIDTH * PANEL_HEIGHT;
            CHECK(memcmp(full_panel.reflectance, row_panel.reflectance, sizeof(float) * pixel_count) == 0);
            CHECK(memcmp(full_panel.net_drive, row_panel.net_drive, sizeof(int32_t) * pixel_count) == 0);
            CHECK(memcmp(squid_engine_glass_state(full_engine), squid_engine_glass_state(row_engine),
                         IMAGE_BYTES) == 0);
            CHECK_EQUAL_INT(full_stats.frames_scanned, row_stats.frames_scanned);
            CHECK_EQUAL_INT(full_stats.dirty_rows, row_stats.dirty_rows);

            /* A later full-image update starts from the same glass state. */
            fill_random_image(start_image);
            squid_update_request_t after = make_request(start_image, SQUID_MODE_GC16);
            CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(full_engine, &after, &full_sink, NULL));
            CHECK_EQUAL_INT(SQUID_OK, squid_engine_update(row_engine, &after, &row_sink, NULL));
            CHECK(memcmp(full_panel.reflectance, row_panel.reflectance, sizeof(float) * pixel_count) == 0);

            squid_engine_destroy(full_engine);
            squid_engine_destroy(row_engine);
            squid_sim_panel_free(&full_panel);
            squid_sim_panel_free(&row_panel);
        }
    }
}

/* The caller tells from frames_scanned whether the panel was driven. */
static void test_refused_updates_fill_in_the_stats(void) {
    static uint8_t target_image[IMAGE_BYTES] __attribute__((aligned(4)));
    memset(target_image, 0x00, sizeof(target_image));
    squid_engine_t* engine = create_engine(SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
    recording_sink_t recorder;
    recording_sink_reset(&recorder, SQUID_PACKING_FIRST_PIXEL_HIGH_BITS);
    squid_frame_sink_t sink = recording_sink(&recorder);

    const int no_such_mode = 99;
    squid_update_request_t request = make_request(target_image, no_such_mode);
    squid_update_stats_t stats = {.frames_scanned = 7};
    CHECK_EQUAL_INT(SQUID_ERR_NOT_FOUND, squid_engine_update(engine, &request, &sink, &stats));
    CHECK_EQUAL_INT(0, stats.frames_scanned);

    request = make_request(target_image, SQUID_MODE_DU);
    request.target_image = NULL;
    stats.frames_scanned = 7;
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_engine_update(engine, &request, &sink, &stats));
    CHECK_EQUAL_INT(0, stats.frames_scanned);
    squid_engine_destroy(engine);
}

static void run_suite(void) {
    RUN_TEST(test_planned_update_matches_unplanned_reference);
    RUN_TEST(test_differential_update_never_drives_unchanged_pixels);
    RUN_TEST(test_drive_all_pixels_drives_unchanged_pixels_too);
    RUN_TEST(test_area_limits_driving_and_glass_state);
    RUN_TEST(test_area_past_the_panel_is_cut_off);
    RUN_TEST(test_no_change_scans_nothing);
    RUN_TEST(test_refused_updates_fill_in_the_stats);
    RUN_TEST(test_sink_failure_leaves_glass_state_unchanged);
    RUN_TEST(test_tables_with_phase_times_are_refused);
    RUN_TEST(test_du_moves_pixels_toward_their_targets);
    RUN_TEST(test_unreachable_targets_are_refused);
    RUN_TEST(test_every_frame_matches_waveform_table);
    RUN_TEST(test_start_all_transitions_at_once_keeps_each_sequence);
    RUN_TEST(test_rejects_unaligned_target_image);
    RUN_TEST(test_rejects_bad_configuration);
    RUN_TEST(test_queueing_sink_gets_same_frames_without_overwrites);
    RUN_TEST(test_queueing_sink_is_finished_after_a_failure);
    RUN_TEST(test_copier_failure_leaves_glass_state_unchanged);
    RUN_TEST(test_copier_never_overfills_the_ring);
    RUN_TEST(test_one_row_target_matches_full_image);
}

int main(void) {
    printf("test_engine: direct kernel\n");
    engines_use_transition_buffer = false;
    run_suite();
    printf("test_engine: transition buffer (vector kernel: %s)\n",
           squid_vector_kernel_available() ? "yes" : "no");
    engines_use_transition_buffer = true;
    run_suite();
    printf("test_engine: transition buffer, band copier copying at once\n");
    engines_copier_mode = COPIER_EAGER;
    run_suite();
    printf("test_engine: transition buffer, band copier copying when waited for\n");
    engines_copier_mode = COPIER_DEFERRED;
    run_suite();
    return test_summary();
}
