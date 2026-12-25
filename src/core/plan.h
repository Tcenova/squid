/** @file
 * SQUID: frame planner. Internal to the library (not a public header).
 *
 * A waveform with N phases normally means N rendered frames. Often several
 * consecutive phases drive the transitions actually present in an update the
 * same way: DU is mostly repeats, and GC16 has long runs. The planner merges
 * those into runs: render the frame once, scan it `frame_count` times. On
 * hardware a repeat plays the same DMA list again, so it costs no CPU time.
 *
 * It can also drop phases at the start of the waveform that drive none of the
 * present transitions; they would only add scan time. Trailing hold phases
 * are always kept (see SQUID_PLAN_SKIP_IDLE_LEADING_PHASES).
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "squid/squid_types.h"
#include "squid/squid_waveform.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Longest waveform the planner accepts (the longest vendored table has 48 phases). */
#define SQUID_PLAN_MAX_PHASES 256

/** Consecutive phases that render to the same frame. */
typedef struct {
    uint16_t phase_index; /**< first phase of the run; its table is the one rendered */
    uint16_t frame_count; /**< how many consecutive frames show it (at least 1) */
} squid_phase_run_t;

/** The frames of one update: runs of phases, each rendered once. */
typedef struct {
    int run_count;               /**< entries used in runs */
    int total_frames;            /**< sum of frame_count: frames the panel will see */
    int waveform_phase_count;    /**< phases in the waveform before planning */
    int skipped_leading_phases;  /**< idle phases dropped from the start */
    squid_phase_run_t runs[SQUID_PLAN_MAX_PHASES]; /**< in scan order */
} squid_frame_plan_t;

/** Flags for squid_frame_plan_build(). */
enum {
    /**
     * Drop phases at the start that drive nothing in `transitions`. Idle
     * phases after the first driving phase are always kept, in the middle
     * and at the end. A pixel of an active-matrix panel keeps the voltage of
     * the last frame written to it (the TFT holds its storage capacitor while
     * the gate is off), so a trailing hold phase is what takes the drive off
     * the ink: dropping it lets the last push act until the charge leaks away.
     */
    SQUID_PLAN_SKIP_IDLE_LEADING_PHASES = 1u << 0,
    /** Never merge phases: one run per phase (the reference behaviour). */
    SQUID_PLAN_NO_MERGING = 1u << 1,
};

/**
 * Plan the frames for one update. `transitions` NULL means all 256.
 * If every phase is idle and leading-idle skipping is on, the plan has no runs.
 */
squid_err_t squid_frame_plan_build(const squid_waveform_phases_t* phases,
                               const squid_transition_set_t* transitions, unsigned plan_flags,
                               squid_frame_plan_t* plan);

#ifdef __cplusplus
}
#endif
