/*
 * SQUID: a complete display from one board description. See squid_display.h.
 *
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_display.h"

#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp32/timer_task.h"

static const char* TAG = "squid_display";

#define DEFAULT_FRAME_BUFFER_COUNT 3

/* Time allowed for one update or VCOM calibration, on top of the hold, before
 * a safety timer in the power supply may switch the panel off. */
#define POWER_LIMIT_MARGIN_MS 30000u

/* A power-off that fails is tried again this often ... */
#define POWER_OFF_RETRY_MS 100
/* ... and squid_display_power_off() keeps trying for this long. */
#define POWER_OFF_WAIT_MS 1000

/* What the engine's transition buffer and several frame buffers need. */
#define WIDTH_MULTIPLE 32
#define FRAME_BYTES_MULTIPLE 16

#define DEFAULT_TEMPERATURE_CELSIUS 25
#define TEMPERATURE_REFRESH_US 60000000
#define TEMPERATURE_RETRY_US 5000000 /* after a reading that failed */
/* Readings outside this range are taken as a bus or sensor error. */
#define PLAUSIBLE_MIN_CELSIUS (-20)
#define PLAUSIBLE_MAX_CELSIUS 70

#define BUFFER_ALIGNMENT 16
/* The longest data cache line of the supported chips. */
#define CACHE_LINE_BYTES_MAX 64

struct squid_display {
    const squid_board_t* board;
    uint32_t power_hold_ms;
    size_t image_bytes;
    squid_display_waveforms_t waveforms;

    squid_power_ops_t power;
    SemaphoreHandle_t power_lock;       /* the fields below, against the hold timer */
    esp_timer_handle_t power_off_timer; /* ends the hold, or retries a power-off */
    bool powered;
    bool power_off_failing;             /* reported once */
    bool destroying;

    squid_scan_t* scan;
    squid_engine_t* engine;
    uint8_t* glass_state;       /* the engine's, 4 bits per pixel */
    uint8_t* frame_buffer;
    uint8_t* transition_buffer;
    uint8_t* white_row;         /* target of a clearing pass, 4 bits per pixel */

    bool needs_full;  /* the next update drives every pixel */
    bool needs_clear; /* the next update clears to white first */

    int temperature_celsius;    /* the last good reading; before one, the default */
    int64_t temperature_due_us; /* when to read it again */
    bool temperature_failing;   /* logged */
};

/* ---- power (callers hold power_lock) ---- */

/* A failure is tried again by the timer until it gets through. */
static squid_err_t power_off_locked(squid_display_t* display) {
    esp_timer_stop(display->power_off_timer);
    display->powered = false;
    squid_err_t result = display->power.power_off(display->power.context);
    if (result == SQUID_OK) {
        display->power_off_failing = false;
        return SQUID_OK;
    }
    if (!display->power_off_failing) {
        ESP_LOGE(TAG, "panel power-off failed (result %d): retrying every %d ms", (int)result, POWER_OFF_RETRY_MS);
        display->power_off_failing = true;
    }
    if (!display->destroying) esp_timer_start_once(display->power_off_timer, POWER_OFF_RETRY_MS * 1000);
    return result;
}

/* Rails and VCOM up, outputs enabled: from the hold, or by a full power-up. */
static squid_err_t power_on_locked(squid_display_t* display) {
    const squid_power_ops_t* power = &display->power;
    esp_timer_stop(display->power_off_timer);
    if (display->powered && ((power->check_power && power->check_power(power->context) != SQUID_OK) ||
                             power->set_vcom_enabled(power->context, true) != SQUID_OK)) {
        ESP_LOGE(TAG, "panel power lost since the last update");
        display->powered = false;
    }
    if (!display->powered) {
        squid_err_t result = power->power_on(power->context);
        if (result != SQUID_OK) {
            power_off_locked(display);
            return result;
        }
        display->powered = true;
    }
    squid_err_t result = power->set_output_enable(power->context, true);
    if (result != SQUID_OK) {
        ESP_LOGE(TAG, "panel outputs not enabled (result %d)", (int)result);
        power_off_locked(display);
    }
    return result;
}

/* After the panel was driven: starts the hold, or powers off when there is none
 * or the drive failed. */
static void hold_or_power_off_locked(squid_display_t* display, bool succeeded) {
    const squid_power_ops_t* power = &display->power;
    /* Outputs that may still be on must not stay on held rails. */
    if (power->set_output_enable(power->context, false) != SQUID_OK) succeeded = false;
    if (succeeded && display->power_hold_ms && power->set_vcom_enabled &&
        power->set_vcom_enabled(power->context, false) == SQUID_OK &&
        esp_timer_start_once(display->power_off_timer, (uint64_t)display->power_hold_ms * 1000) == ESP_OK) {
        return;
    }
    power_off_locked(display);
}

/* The hold is over, or a power-off has to be tried again. An update in progress
 * has the lock, and ends with a new hold or a power-off of its own. */
static void power_off_timer_fired(void* context) {
    squid_display_t* display = context;
    if (xSemaphoreTake(display->power_lock, 0) != pdTRUE) return;
    if (!display->destroying) power_off_locked(display);
    xSemaphoreGive(display->power_lock);
}

/* ---- updates ---- */

/* The temperature to choose waveform tables for, read again now and then. A
 * reading that fails keeps the last good one and is tried again soon: with the
 * default in its place, a cold panel would get a warm one's drive for a minute. */
static int panel_temperature(squid_display_t* display) {
    const squid_board_t* board = display->board;
    int64_t now_us = esp_timer_get_time();
    if (!board->read_temperature || now_us < display->temperature_due_us) return display->temperature_celsius;
    int celsius = 0;
    squid_err_t result = board->read_temperature(board->context, &celsius);
    bool good = result == SQUID_OK && celsius >= PLAUSIBLE_MIN_CELSIUS && celsius <= PLAUSIBLE_MAX_CELSIUS;
    if (good) {
        display->temperature_celsius = celsius;
    } else if (!display->temperature_failing) {
        ESP_LOGE(TAG, "temperature not read (result %d, value %d): using %d C, trying again", (int)result, celsius,
                 display->temperature_celsius);
    }
    display->temperature_failing = !good;
    display->temperature_due_us = now_us + (good ? TEMPERATURE_REFRESH_US : TEMPERATURE_RETRY_US);
    return display->temperature_celsius;
}

static squid_err_t run_pass(squid_display_t* display, const uint8_t* image, const squid_waveform_t* waveform,
                            int mode, unsigned flags, squid_update_stats_t* stats) {
    const squid_frame_sink_t sink = squid_scan_sink(display->scan);
    const squid_update_request_t request = {
        .target_image = image,
        .waveform = waveform,
        .mode = mode,
        .temperature_celsius = panel_temperature(display),
        .flags = flags,
    };
    return squid_engine_update(display->engine, &request, &sink, stats);
}

static squid_err_t run_refresh(squid_display_t* display, const uint8_t* image, squid_refresh_t refresh,
                               squid_update_stats_t* stats) {
    const squid_display_waveforms_t* waveforms = &display->waveforms;
    switch (refresh) {
        case SQUID_REFRESH_FAST:
            return run_pass(display, image, waveforms->fast, SQUID_MODE_DU, 0, stats);
        case SQUID_REFRESH_PARTIAL:
            /* Unchanged pixels are left alone, so delayed starts have nothing to
             * line up with: all transitions start at once. */
            return run_pass(display, image, waveforms->partial, SQUID_MODE_GC16,
                            SQUID_UPDATE_START_ALL_TRANSITIONS_AT_ONCE, stats);
        case SQUID_REFRESH_FULL:
            return run_pass(display, image, waveforms->full, SQUID_MODE_GC16, SQUID_UPDATE_DRIVE_ALL_PIXELS,
                            stats);
        case SQUID_REFRESH_CLEAR: {
            squid_err_t result =
                run_pass(display, display->white_row, waveforms->full, SQUID_MODE_GC16,
                         SQUID_UPDATE_DRIVE_ALL_PIXELS | SQUID_UPDATE_TARGET_IS_ONE_ROW, stats);
            if (result != SQUID_OK) return result;
            squid_update_stats_t clearing = *stats;
            result = run_pass(display, image, waveforms->full, SQUID_MODE_GC16, SQUID_UPDATE_DRIVE_ALL_PIXELS,
                              stats);
            stats->frames_scanned += clearing.frames_scanned;
            stats->frames_rendered += clearing.frames_rendered;
            if (stats->render_max_us < clearing.render_max_us) stats->render_max_us = clearing.render_max_us;
            return result;
        }
    }
    return SQUID_ERR_ARG;
}

squid_err_t squid_display_update(squid_display_t* display, const uint8_t* image, squid_refresh_t refresh,
                                 squid_display_stats_t* stats_out) {
    if (stats_out) memset(stats_out, 0, sizeof(*stats_out));
    if (!display || !image || refresh < SQUID_REFRESH_FAST || refresh > SQUID_REFRESH_CLEAR) return SQUID_ERR_ARG;
    if (display->needs_clear) {
        refresh = SQUID_REFRESH_CLEAR;
    } else if (display->needs_full && refresh < SQUID_REFRESH_FULL) {
        refresh = SQUID_REFRESH_FULL;
    }

    squid_display_stats_t stats = {.refresh = refresh};
    squid_scan_stats_t scan_before;
    squid_scan_stats_t scan_after;
    squid_scan_get_stats(display->scan, &scan_before);
    xSemaphoreTake(display->power_lock, portMAX_DELAY);
    int64_t start_us = esp_timer_get_time();
    squid_err_t result = power_on_locked(display);
    stats.power_on_us = (uint32_t)(esp_timer_get_time() - start_us);
    if (result != SQUID_OK) {
        ESP_LOGE(TAG, "panel power-up failed (result %d): image not shown", (int)result);
        display->needs_full = true;
    } else {
        result = run_refresh(display, image, refresh, &stats.update);
        /* The engine refused the refresh: nothing was driven. */
        bool refused = (result == SQUID_ERR_NOT_FOUND || result == SQUID_ERR_ARG) && !stats.update.frames_scanned;
        if (result == SQUID_OK && display->power.check_power) {
            result = display->power.check_power(display->power.context);
            if (result != SQUID_OK) ESP_LOGE(TAG, "power fault during the update");
        }
        hold_or_power_off_locked(display, result == SQUID_OK || refused);
        if (result == SQUID_OK) {
            display->needs_full = false;
            display->needs_clear = false;
        } else if (!refused) {
            /* Part of the waveform may have reached the panel. It then shows
             * neither image, and a FULL would drive every pixel from a level it
             * does not have. */
            display->needs_clear = true;
        }
    }
    stats.duration_us = (uint32_t)(esp_timer_get_time() - start_us);
    xSemaphoreGive(display->power_lock);

    squid_scan_get_stats(display->scan, &scan_after);
    stats.filler_frames = scan_after.late_frames - scan_before.late_frames;
    stats.average_frame_us = scan_after.last_stream_average_frame_us;
    stats.temperature_celsius = display->temperature_celsius;
    if (stats_out) *stats_out = stats;
    return result;
}

squid_err_t squid_display_set_glass(squid_display_t* display, const uint8_t* image) {
    if (!display || !image) return SQUID_ERR_ARG;
    memcpy(display->glass_state, image, display->image_bytes);
    display->needs_full = false;
    display->needs_clear = false;
    return SQUID_OK;
}

squid_err_t squid_display_power_off(squid_display_t* display) {
    if (!display) return SQUID_ERR_ARG;
    int64_t give_up_us = esp_timer_get_time() + POWER_OFF_WAIT_MS * 1000LL;
    while (true) {
        xSemaphoreTake(display->power_lock, portMAX_DELAY);
        squid_err_t result = power_off_locked(display);
        xSemaphoreGive(display->power_lock);
        if (result == SQUID_OK) return SQUID_OK;
        if (esp_timer_get_time() >= give_up_us) return SQUID_ERR_POWER;
        vTaskDelay(pdMS_TO_TICKS(POWER_OFF_RETRY_MS));
    }
}

/* ---- VCOM ---- */

typedef struct {
    squid_scan_t* scan;
    const uint8_t** rows; /* every row points at one all-hold row */
    int row_count;
} null_frames_t;

/* squid_null_frame_scanner_t */
static squid_err_t scan_null_frames(void* context, int frame_count) {
    const null_frames_t* null_frames = context;
    return squid_scan_frame(null_frames->scan, null_frames->rows, null_frames->row_count, frame_count);
}

squid_err_t squid_display_calibrate_vcom(squid_display_t* display, int* millivolts_out) {
    if (!display || !millivolts_out) return SQUID_ERR_ARG;
    const squid_power_ops_t* power = &display->power;
    if (!power->measure_vcom || !power->set_vcom_millivolts) return SQUID_ERR_UNSUPPORTED;

    const squid_panel_timing_t* panel = display->board->panel;
    uint8_t* hold_row = heap_caps_aligned_calloc(BUFFER_ALIGNMENT, 1, panel->width / 4u,
                                                 MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    const uint8_t** rows = heap_caps_malloc(sizeof(*rows) * panel->height, MALLOC_CAP_INTERNAL);
    squid_err_t result = SQUID_ERR_NO_MEM;
    if (hold_row && rows) {
        for (int row = 0; row < panel->height; row++) rows[row] = hold_row; /* SQUID_DRIVE_HOLD is 0 */
        null_frames_t null_frames = {.scan = display->scan, .rows = rows, .row_count = panel->height};
        int millivolts = 0;
        xSemaphoreTake(display->power_lock, portMAX_DELAY);
        result = power_on_locked(display);
        if (result == SQUID_OK) {
            display->needs_clear = true;
            result = power->measure_vcom(power->context, scan_null_frames, &null_frames, &millivolts);
            /* A fault meanwhile makes the reading worthless. */
            if (result == SQUID_OK && power->check_power) result = power->check_power(power->context);
            if (result == SQUID_OK) result = power->set_vcom_millivolts(power->context, millivolts);
            if (result == SQUID_OK) *millivolts_out = millivolts;
            hold_or_power_off_locked(display, result == SQUID_OK);
        }
        xSemaphoreGive(display->power_lock);
    }
    heap_caps_free(rows);
    heap_caps_free(hold_row);
    return result;
}

/* ---- create / destroy ---- */

static uint8_t* allocate_image_memory(size_t bytes) {
    return heap_caps_aligned_alloc(BUFFER_ALIGNMENT, bytes, MALLOC_CAP_SPIRAM);
}

static uint8_t* allocate_frame_memory(size_t bytes) {
    uint8_t* memory = heap_caps_aligned_alloc(BUFFER_ALIGNMENT, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (memory) return memory;
    /* Where the heap does not count PSRAM as DMA memory (ESP32-S3), ask for
     * whole cache lines instead. */
    size_t whole_lines = (bytes + CACHE_LINE_BYTES_MAX - 1) / CACHE_LINE_BYTES_MAX * CACHE_LINE_BYTES_MAX;
    return heap_caps_aligned_alloc(CACHE_LINE_BYTES_MAX, whole_lines, MALLOC_CAP_SPIRAM);
}

static squid_err_t create_power(squid_display_t* display, const squid_display_config_t* config) {
    uint32_t hold_ms = config->power_hold_ms;
    const squid_power_options_t options = {
        .vcom_millivolts = config->vcom_millivolts,
        .power_on_limit_ms = hold_ms > UINT32_MAX - POWER_LIMIT_MARGIN_MS ? UINT32_MAX : hold_ms + POWER_LIMIT_MARGIN_MS,
    };
    squid_power_ops_t power = {0};
    squid_err_t result = display->board->create_power(display->board->context, &options, &power);
    if (result != SQUID_OK) return result;
    display->power = power;
    return power.power_on && power.power_off && power.set_output_enable ? SQUID_OK : SQUID_ERR_ARG;
}

static squid_err_t create_engine(squid_display_t* display, int frame_buffer_count) {
    const squid_panel_timing_t* panel = display->board->panel;
    size_t pixels = (size_t)panel->width * panel->height;
    display->glass_state = allocate_image_memory(display->image_bytes);
    display->transition_buffer = allocate_image_memory(pixels);
    display->frame_buffer = allocate_frame_memory((size_t)frame_buffer_count * (pixels / 4));
    display->white_row = heap_caps_aligned_alloc(BUFFER_ALIGNMENT, panel->width / 2u, MALLOC_CAP_8BIT);
    if (!display->glass_state || !display->transition_buffer || !display->frame_buffer || !display->white_row) {
        return SQUID_ERR_NO_MEM;
    }
    memset(display->white_row, SQUID_LEVEL_WHITE << 4 | SQUID_LEVEL_WHITE, panel->width / 2u);
    const squid_engine_config_t engine_config = {
        .width = panel->width,
        .height = panel->height,
        .packing = display->board->packing,
        .use_transition_buffer = true,
        .frame_buffer_count = frame_buffer_count,
        .glass_state_buffer = display->glass_state,
        .frame_buffer = display->frame_buffer,
        .transition_buffer = display->transition_buffer,
        .clock_us = esp_timer_get_time,
    };
    return squid_engine_create(&engine_config, &display->engine);
}

squid_err_t squid_display_create(const squid_display_config_t* config, squid_display_t** display_out) {
    if (!config || !display_out) return SQUID_ERR_ARG;
    *display_out = NULL;
    const squid_board_t* board = config->board;
    if (!board || !board->panel || !board->create_power || !board->get_waveforms ||
        config->frame_buffer_count < 0 || config->frame_buffer_count > SQUID_ENGINE_MAX_FRAME_BUFFERS) {
        return SQUID_ERR_ARG;
    }
    size_t frame_bytes = (size_t)board->panel->width / 4 * board->panel->height;
    if (board->panel->width % WIDTH_MULTIPLE || frame_bytes % FRAME_BYTES_MULTIPLE) {
        ESP_LOGE(TAG, "panel size %d x %d not supported: see squid_board_t.panel", board->panel->width,
                 board->panel->height);
        return SQUID_ERR_ARG;
    }
    squid_display_t* display = heap_caps_calloc(1, sizeof(*display), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!display) return SQUID_ERR_NO_MEM;
    display->board = board;
    display->power_hold_ms = config->power_hold_ms;
    display->image_bytes = (size_t)board->panel->width / 2 * board->panel->height;
    display->needs_clear = true;
    display->temperature_celsius = DEFAULT_TEMPERATURE_CELSIUS;

    squid_err_t result = SQUID_ERR_NO_MEM;
    display->power_lock = xSemaphoreCreateMutex();
    if (!display->power_lock) goto failed;
    const esp_timer_create_args_t timer_args = {
        .callback = power_off_timer_fired,
        .arg = display,
        .name = "squid_hold",
    };
    if (esp_timer_create(&timer_args, &display->power_off_timer) != ESP_OK) goto failed;

    if (board->prepare && (result = board->prepare(board->context)) != SQUID_OK) goto failed;
    if ((result = create_power(display, config)) != SQUID_OK) goto failed;
    const squid_scan_config_t scan_config = {
        .panel = board->panel,
        .pins = board->pins,
        .rows_may_be_in_external_memory = true,
    };
    if ((result = squid_scan_create(&scan_config, &display->scan)) != SQUID_OK) goto failed;
    int frame_buffer_count = config->frame_buffer_count ? config->frame_buffer_count : DEFAULT_FRAME_BUFFER_COUNT;
    if ((result = create_engine(display, frame_buffer_count)) != SQUID_OK) goto failed;
    if ((result = board->get_waveforms(board->context, &display->waveforms)) != SQUID_OK) goto failed;
    result = SQUID_ERR_NOT_FOUND;
    if (!display->waveforms.full) goto failed;
    if (!display->waveforms.partial) display->waveforms.partial = display->waveforms.full;
    if (!display->waveforms.fast) display->waveforms.fast = display->waveforms.full;
    *display_out = display;
    return SQUID_OK;

failed:
    ESP_LOGE(TAG, "display creation failed (result %d)", (int)result);
    squid_display_destroy(display);
    return result;
}

void squid_display_destroy(squid_display_t* display) {
    if (!display) return;
    if (display->power.power_off && squid_display_power_off(display) != SQUID_OK) {
        ESP_LOGE(TAG, "destroyed with the panel still powered");
    }
    if (display->power_off_timer) {
        xSemaphoreTake(display->power_lock, portMAX_DELAY);
        display->destroying = true;
        esp_timer_stop(display->power_off_timer);
        xSemaphoreGive(display->power_lock);
        squid_flush_timer_task(); /* no callback may run once the memory is freed */
        esp_timer_delete(display->power_off_timer);
    }
    if (display->power.destroy) display->power.destroy(display->power.context);
    squid_engine_destroy(display->engine);
    squid_scan_destroy(display->scan);
    heap_caps_free(display->white_row);
    heap_caps_free(display->frame_buffer);
    heap_caps_free(display->transition_buffer);
    heap_caps_free(display->glass_state);
    if (display->power_lock) vSemaphoreDelete(display->power_lock);
    heap_caps_free(display);
}

const squid_scan_timing_t* squid_display_timing(const squid_display_t* display) {
    return display ? squid_scan_get_timing(display->scan) : NULL;
}
