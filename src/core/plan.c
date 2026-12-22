/*
 * squid: frame planner (see squid_plan.h).
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_plan.h"

#include <string.h>

/* Append a new run starting at `phase_index`. */
static void start_run(squid_frame_plan_t* plan, int phase_index) {
    squid_phase_run_t* run = &plan->runs[plan->run_count];
    run->phase_index = (uint16_t)phase_index;
    run->frame_count = 1;
    plan->run_count++;
}

squid_err_t squid_frame_plan_build(const squid_waveform_phases_t* phases,
                               const squid_transition_set_t* transitions, unsigned plan_flags,
                               squid_frame_plan_t* plan) {
    if (!phases || !plan) return SQUID_ERR_ARG;
    int phase_count = squid_waveform_phase_count(phases);
    if (phase_count <= 0 || phase_count > SQUID_PLAN_MAX_PHASES) return SQUID_ERR_ARG;

    memset(plan, 0, sizeof(*plan));
    plan->waveform_phase_count = phase_count;

    int first_phase = 0;
    int last_phase = phase_count - 1;
    if (plan_flags & SQUID_PLAN_SKIP_IDLE_LEADING_PHASES) {
        while (first_phase <= last_phase &&
               squid_waveform_phase_is_idle(phases, first_phase, transitions)) {
            first_phase++;
        }
        plan->skipped_leading_phases = first_phase;
        if (first_phase > last_phase) return SQUID_OK; /* nothing to drive: empty plan */
        /* Trailing idle phases are kept: see SQUID_PLAN_SKIP_IDLE_LEADING_PHASES. */
    }

    bool merging_allowed = (plan_flags & SQUID_PLAN_NO_MERGING) == 0;
    for (int phase_index = first_phase; phase_index <= last_phase; phase_index++) {
        plan->total_frames++;
        if (merging_allowed && plan->run_count > 0) {
            squid_phase_run_t* previous_run = &plan->runs[plan->run_count - 1];
            if (squid_waveform_phases_drive_alike(phases, previous_run->phase_index, phase_index,
                                                transitions)) {
                previous_run->frame_count++;
                continue;
            }
        }
        start_run(plan, phase_index);
    }
    return SQUID_OK;
}
