/** @file
 * squid: update engine.
 *
 * Turns "show this 4-bit image" into a sequence of scanned frames:
 *   1. compare the target image with the glass state, find the rows that need
 *      driving and the set of transitions present
 *   2. plan the frames: consecutive phases that drive the present transitions
 *      alike become one frame, scanned several times
 *   3. render each planned frame once and hand it to a frame sink, together
 *      with how many times to scan it
 *
 * A frame reaches the sink as a table of row pointers. Every row that drives
 * nothing points at one shared all-hold row. A hardware backend turns the
 * table straight into a DMA descriptor chain (repeated rows and frames then
 * cost no memory and no CPU); the simulator applies it to a panel model.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stddef.h>

#include "squid_types.h"
#include "squid_waveform.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Where rendered frames go: a hardware scan backend or the host simulator.
 *
 * scan_frame receives `row_count` row pointers, each pointing at width / 4
 * bytes of packed drive codes, and must scan that frame `repeat_count` times
 * in a row. The pointer table is only read during the call.
 *
 * A synchronous sink (wait_until_pending and finish both NULL) has scanned
 * the frame when scan_frame returns, so the row data may change right after.
 *
 * A queueing sink returns from scan_frame once the frame is queued, and
 * scans the queued frames back to back with no gap between calls: this keeps
 * the panel's frame period exact, which the waveforms assume (a pixel keeps
 * the voltage of its last frame, so a late frame drives it longer). The row
 * data of a call must then stay unchanged until that call has been scanned:
 *   wait_until_pending(context, n)  returns once at most n calls are still
 *                                   unscanned (queued or being scanned)
 *   finish(context)                 ends the stream: returns once every
 *                                   queued frame has been scanned and the
 *                                   scan has stopped
 * The engine calls finish at the end of every update, also after an error.
 */
typedef struct {
    void* context; /**< passed to every function */
    /** Scans (or queues) one frame `repeat_count` times. */
    squid_err_t (*scan_frame)(void* context, const uint8_t* const* drive_rows, int row_count,
                            int repeat_count);
    /** Queueing sinks only: waits until at most `pending_calls_allowed` calls are unscanned. */
    squid_err_t (*wait_until_pending)(void* context, int pending_calls_allowed);
    /** Queueing sinks only: ends the stream once everything queued is scanned. */
    squid_err_t (*finish)(void* context);
} squid_frame_sink_t;

/** Most frame buffers an engine rotates through (squid_engine_config_t). */
#define SQUID_ENGINE_MAX_FRAME_BUFFERS 4

/**
 * Optional copier that feeds the renderer from fast memory. With a transition
 * buffer in slow memory (PSRAM), each frame reads up to width * height bytes
 * of it; through the CPU cache those reads stall the render kernel. With a
 * copier, the engine has bands of transition rows copied into a small ring
 * in fast memory (squid_engine_config_t.band_buffer) while it renders the band
 * before, so the kernel reads fast memory only.
 *
 * Copies must complete in the order they were started (one DMA channel does).
 * The engine calls begin_frame when no copy is outstanding, then start_copy
 * any number of times, and wait_copies before it reads a band.
 */
typedef struct {
    void* context; /**< passed to every function */
    /** Resets the count of completed copies to 0. */
    void (*begin_frame)(void* context);
    /** Starts copying `size` bytes and returns without waiting for the copy.
     * The source may be in cached memory: the copier makes the copy see
     * what the CPU last wrote there. */
    squid_err_t (*start_copy)(void* context, void* destination, const void* source, size_t size);
    /** Blocks until `copy_count` copies started since begin_frame have completed. */
    squid_err_t (*wait_copies)(void* context, uint32_t copy_count);
} squid_row_copier_t;

/** Engine options, fixed for the engine's lifetime. Zero-initialise, then set. */
typedef struct {
    int width;  /**< pixels per row along the source drivers; must be a multiple of 8 */
    int height; /**< rows (gate lines) */
    squid_code_packing_t packing; /**< the board's bus wiring (squid_code_packing_t) */
    /**
     * Transition buffer: one byte per pixel (width * height), filled once per
     * update, so each frame only looks codes up instead of first pairing the
     * target and glass levels. Enables the vector kernel. Costs memory
     * (832 KB for 1216 x 684; put it in PSRAM) and needs width % 32 == 0.
     */
    bool use_transition_buffer;
    /**
     * Frames rendered ahead of the scan, 1..SQUID_ENGINE_MAX_FRAME_BUFFERS
     * (0 means 1). With a queueing sink, 2 lets the engine render the next
     * frame while the current one is scanned (it has about 0.9 of a frame,
     * 10.6 ms at 85 Hz: from the end of the frame before to the current
     * frame's decision point); 3 also absorbs one slow render. With 1, each frame must be scanned before the next is
     * rendered, so a queueing sink fills the wait with all-hold frames.
     * Each costs width / 4 * height bytes (208 KB for 1216 x 684).
     */
    int frame_buffer_count;
    /* Optional caller-provided buffers. NULL means the engine allocates them. */
    uint8_t* glass_state_buffer; /**< optional (NULL: allocated): width / 2 * height bytes, 4-byte aligned */
    uint8_t* frame_buffer;       /**< optional (NULL: allocated): frame_buffer_count * width / 4 *
                                    height bytes, 16-byte aligned (the frames back to back) */
    uint8_t* transition_buffer;  /**< optional (NULL: allocated): width * height bytes, 16-byte aligned */
    /** Optional microsecond clock. When set, updates report where their time
     * goes before the first frame (squid_update_stats_t *_us fields). */
    int64_t (*clock_us)(void);
    /**
     * Optional, with a transition buffer only: render from bands of rows
     * copied into fast memory (see squid_row_copier_t). NULL renders straight
     * from the transition buffer.
     *   band_buffer: band_slots * band_rows * width bytes, 16-byte aligned,
     *                in memory the copier can write and the CPU reads fast
     *                (internal RAM). The caller allocates it: only it knows
     *                which memory that is.
     *   band_rows:   rows per band (at least 1).
     *   band_slots:  bands in the ring (at least 2): one being rendered, the
     *                others being copied ahead.
     * 2 slots of 12 rows cost 2 * 12 * 1216 = 29 KB for a 1216-pixel panel.
     */
    const squid_row_copier_t* row_copier;
    uint8_t* band_buffer; /**< see row_copier */
    int band_rows;        /**< see row_copier */
    int band_slots;       /**< see row_copier */
} squid_engine_config_t;

/** An engine: its buffers and the glass state. One update at a time. */
typedef struct squid_engine squid_engine_t;

/**
 * All-hold frames scanned at the end of every update that drove anything.
 * A pixel keeps the voltage of the last frame written to it; one all-hold
 * frame rewrites every pixel to 0 V, so no push keeps acting after the update.
 */
#define SQUID_ENGINE_DISCHARGE_FRAMES 1

/** Flags for squid_update_request_t.flags. */
enum {
    /** Drive every pixel in the area, unchanged pixels included (a "full"
     * refresh). Default is differential: unchanged pixels and rows get no drive. */
    SQUID_UPDATE_DRIVE_ALL_PIXELS = 1u << 0,
    /** Render every phase: no merging and no leading-idle skipping. Used by the
     * tests as the reference to compare the planned path against. */
    SQUID_UPDATE_NO_PLANNING = 1u << 1,
    /** Keep idle phases at the start of the waveform (those at the end are
     * always kept). */
    SQUID_UPDATE_KEEP_IDLE_LEADING_PHASES = 1u << 2,
    /**
     * Start every transition's drive in the first frame, instead of where the
     * waveform table puts it. Tables line transitions up to finish together,
     * so a short one waits idle phases before its first push (in one tested
     * GC16 table: 16-28 idle phases for black and white, which only the flash of
     * unchanged pixels uses). Each pixel still gets exactly its table
     * sequence, gaps inside it included; only the idle phases before its
     * first push go. The update is as long as the longest sequence present,
     * plus the table's trailing hold phases. Pixels then finish at different
     * times during the update; the end state is the same. (Tables with
     * per-phase times are refused; see squid_engine_update.)
     */
    SQUID_UPDATE_START_ALL_TRANSITIONS_AT_ONCE = 1u << 3,
    /**
     * target_image is one row (width / 2 bytes), the target of every row: a
     * uniform target such as all white without a full image buffer (a
     * clearing pass on a 1216 x 684 panel then needs 608 bytes, not 416 KB).
     */
    SQUID_UPDATE_TARGET_IS_ONE_ROW = 1u << 4,
};

/** One update: what to show, where, and with which waveform mode. */
typedef struct {
    const uint8_t* target_image; /**< 4-bit image, same size as the panel (or one row, see
                                    SQUID_UPDATE_TARGET_IS_ONE_ROW), 4-byte aligned */
    const squid_waveform_t* waveform; /**< tables to drive with (see squid_waveform.h) */
    int mode;                    /**< SQUID_MODE_* */
    int temperature_celsius;     /**< picks the waveform's temperature range; the caller measures
                                    it (squid reads no sensor). 25 if none is available. */
    const squid_rect_t* area;      /**< NULL = whole panel; widened horizontally to multiples of 8 */
    unsigned flags;              /**< SQUID_UPDATE_* */
} squid_update_request_t;

/** What one update did and where its time went. */
typedef struct {
    int frames_scanned;    /**< frames the panel sees (sum of repeats) */
    int frames_rendered;   /**< frames the CPU computed */
    int rows_rendered;     /**< rows passed through the drive-code kernel */
    int rows_sent_as_zero; /**< row slots that pointed at the shared all-hold row */
    int rows_skipped_idle_in_phase; /**< dirty rows not rendered because nothing in them
                                       is driven in that frame's phase */
    int dirty_rows;        /**< rows with at least one pixel to drive */
    int waveform_phases;   /**< phases in the chosen waveform table */
    int skipped_phases;    /**< idle leading phases the planner dropped */
    int discharge_frames;  /**< all-hold frames added at the end (see squid_engine_update) */
    int rescheduled_phases; /**< phases after SQUID_UPDATE_START_ALL_TRANSITIONS_AT_ONCE; 0 if not used */
    /** Only with squid_engine_config_t.clock_us; otherwise 0. */
    int32_t analysis_us;           /**< comparing target and glass state, row by row */
    int32_t planning_us;           /**< rescheduling and frame planning */
    int32_t first_frame_render_us; /**< rendering the first frame */
    int32_t glass_commit_us;       /**< copying the target into the glass state at the end */
    int32_t render_total_us;       /**< all frames rendered (lookup tables + kernel), summed */
    int32_t render_max_us;         /**< the slowest single frame */
    int32_t sink_wait_total_us;    /**< time spent waiting for the sink to free a frame buffer */
    int band_copies;               /**< bands copied for the renderer (with a row copier) */
    int32_t copy_wait_total_us;    /**< time the renderer waited for a band copy (with a clock) */
} squid_update_stats_t;

/**
 * Creates an engine and allocates every buffer the config leaves NULL.
 * SQUID_ERR_ARG for an invalid config, SQUID_ERR_NO_MEM if an allocation fails.
 */
squid_err_t squid_engine_create(const squid_engine_config_t* config, squid_engine_t** engine_out);
/** Frees the engine and the buffers it allocated (not the caller's). NULL is allowed. */
void squid_engine_destroy(squid_engine_t* engine);

/**
 * The glass state: the 4-bit image the engine believes the panel shows.
 * It starts all white. It is writable, e.g. after an external full clear.
 */
uint8_t* squid_engine_glass_state(squid_engine_t* engine);
/** Sets every glass state pixel to `level` (0..15), e.g. after a full clear to white. */
void squid_engine_fill_glass_state(squid_engine_t* engine, uint8_t level);

/**
 * Drive the panel from the glass state to the request's target image.
 *
 * Returns SQUID_ERR_NOT_FOUND, with nothing scanned and the glass state
 * unchanged, when the waveform has no table for the mode or the table cannot
 * bring a pixel to its target: SQUID_MODE_DU or SQUID_MODE_A2 would have to drive a
 * pixel to a gray level (they reach black and white only), or the table never drives one
 * of the level changes asked for. Use a gray mode (SQUID_MODE_GC16,
 * SQUID_MODE_GL16) for those targets. Unchanged gray pixels are fine in a
 * differential DU update.
 *
 * On success the glass state equals the target inside the area. If the sink
 * fails, the glass state is left unchanged and SQUID_ERR_SINK is returned; if
 * the row copier fails, the same with SQUID_ERR_IO. After a failure the engine
 * still queues its discharge frame (when any drive frame was queued), so the
 * panel is not left at drive voltage.
 *
 * Tables with per-phase times (EpdWaveformPhases.phase_times) are refused with
 * SQUID_ERR_ARG: every frame is scanned at the panel's one frame period, so
 * those times would be lost and the table's push lengths, and its DC balance,
 * changed.
 *
 * `stats_out` (may be NULL) is filled in on failure too. If an update fails
 * with stats_out->frames_scanned > 0, part of it reached the panel: the panel
 * then shows neither the glass state nor the target. Recover with an update
 * that drives every pixel (SQUID_UPDATE_DRIVE_ALL_PIXELS), preferably from a
 * known level (a clear to white first).
 *
 * The engine does not check panel power. Check it before and after each
 * update (squid_board_ops_t.check_power): an update scanned while the rails
 * are down or faulted reaches the panel wrongly or not at all, yet the engine
 * reports success.
 */
squid_err_t squid_engine_update(squid_engine_t* engine, const squid_update_request_t* request,
                            const squid_frame_sink_t* sink, squid_update_stats_t* stats_out);

#ifdef __cplusplus
}
#endif
