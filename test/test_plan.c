/*
 * squid tests: frame planner (src/core/plan.c).
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_plan.h"
#include "squid/squid_metalio_waveforms.h"
#include "test_framework.h"
#include "test_waveforms.h"

/* Phases, by letter: H = idle (all hold), B = all black, W = all white. */
static const squid_waveform_phases_t* build_pattern(test_waveform_t* synthetic, const char* pattern) {
    int phase_count = 0;
    while (pattern[phase_count]) phase_count++;
    test_waveform_init(synthetic, SQUID_MODE_GC16, 1, phase_count);
    for (int phase_index = 0; phase_index < phase_count; phase_index++) {
        uint8_t drive_code = SQUID_DRIVE_HOLD;
        if (pattern[phase_index] == 'B') drive_code = SQUID_DRIVE_TOWARD_BLACK;
        if (pattern[phase_index] == 'W') drive_code = SQUID_DRIVE_TOWARD_WHITE;
        test_waveform_set_whole_phase(synthetic, 0, phase_index, drive_code);
    }
    return squid_waveform_find_phases(test_waveform_get(synthetic), SQUID_MODE_GC16, 0);
}

static void test_merges_consecutive_identical_phases(void) {
    test_waveform_t synthetic;
    const squid_waveform_phases_t* phases = build_pattern(&synthetic, "BBBWWHB");
    squid_frame_plan_t plan;
    CHECK_EQUAL_INT(SQUID_OK, squid_frame_plan_build(phases, NULL, 0, &plan));
    CHECK_EQUAL_INT(4, plan.run_count);
    CHECK_EQUAL_INT(7, plan.total_frames);
    CHECK_EQUAL_INT(0, plan.runs[0].phase_index);
    CHECK_EQUAL_INT(3, plan.runs[0].frame_count);
    CHECK_EQUAL_INT(3, plan.runs[1].phase_index);
    CHECK_EQUAL_INT(2, plan.runs[1].frame_count);
    CHECK_EQUAL_INT(5, plan.runs[2].phase_index); /* the idle phase in the middle is kept */
    CHECK_EQUAL_INT(6, plan.runs[3].phase_index);
}

static void test_skips_only_leading_idle_phases(void) {
    test_waveform_t synthetic;
    const squid_waveform_phases_t* phases = build_pattern(&synthetic, "HHBHWH");
    squid_frame_plan_t plan;
    CHECK_EQUAL_INT(SQUID_OK, squid_frame_plan_build(phases, NULL, SQUID_PLAN_SKIP_IDLE_LEADING_PHASES, &plan));
    CHECK_EQUAL_INT(2, plan.skipped_leading_phases);
    /* B, H, W and the trailing H (it takes the drive off the ink). */
    CHECK_EQUAL_INT(4, plan.run_count);
    CHECK_EQUAL_INT(4, plan.total_frames);
    CHECK_EQUAL_INT(2, plan.runs[0].phase_index);
    CHECK_EQUAL_INT(5, plan.runs[3].phase_index);
}

static void test_all_idle_gives_empty_plan(void) {
    test_waveform_t synthetic;
    const squid_waveform_phases_t* phases = build_pattern(&synthetic, "HHH");
    squid_frame_plan_t plan;
    CHECK_EQUAL_INT(SQUID_OK, squid_frame_plan_build(phases, NULL, SQUID_PLAN_SKIP_IDLE_LEADING_PHASES, &plan));
    CHECK_EQUAL_INT(0, plan.run_count);
    CHECK_EQUAL_INT(0, plan.total_frames);
}

static void test_no_merging_gives_one_run_per_phase(void) {
    test_waveform_t synthetic;
    const squid_waveform_phases_t* phases = build_pattern(&synthetic, "BBBB");
    squid_frame_plan_t plan;
    CHECK_EQUAL_INT(SQUID_OK, squid_frame_plan_build(phases, NULL, SQUID_PLAN_NO_MERGING, &plan));
    CHECK_EQUAL_INT(4, plan.run_count);
    for (int run_index = 0; run_index < 4; run_index++) {
        CHECK_EQUAL_INT(run_index, plan.runs[run_index].phase_index);
        CHECK_EQUAL_INT(1, plan.runs[run_index].frame_count);
    }
}

static void test_merging_ignores_transitions_not_present(void) {
    test_waveform_t synthetic;
    test_waveform_init(&synthetic, SQUID_MODE_GC16, 1, 2);
    test_waveform_set_toward_target(&synthetic, 0, 0);
    test_waveform_set_toward_target(&synthetic, 0, 1);
    test_waveform_set(&synthetic, 0, 1, 2, 12, SQUID_DRIVE_HOLD); /* differs only for 2 -> 12 */
    const squid_waveform_phases_t* phases =
        squid_waveform_find_phases(test_waveform_get(&synthetic), SQUID_MODE_GC16, 0);

    squid_transition_set_t white_to_black_only;
    squid_transition_set_clear(&white_to_black_only);
    squid_transition_set_add(&white_to_black_only, squid_transition_index(0, 15));

    squid_frame_plan_t plan;
    squid_frame_plan_build(phases, &white_to_black_only, 0, &plan);
    CHECK_EQUAL_INT(1, plan.run_count);
    squid_frame_plan_build(phases, NULL, 0, &plan);
    CHECK_EQUAL_INT(2, plan.run_count);
}

static void test_rejects_bad_arguments(void) {
    squid_frame_plan_t plan;
    CHECK_EQUAL_INT(SQUID_ERR_ARG, squid_frame_plan_build(NULL, NULL, 0, &plan));
}

/* Not a pass/fail check of the numbers: shows how much planning saves on real tables. */
static void test_report_savings_on_metalio_tables(void) {
    squid_metalio_waveforms_init();
    const int modes[] = {SQUID_MODE_DU, SQUID_MODE_GC16, SQUID_MODE_GL16};
    const char* mode_names[] = {"DU", "GC16", "GL16"};

    squid_transition_set_t black_and_white_only;
    squid_transition_set_clear(&black_and_white_only);
    squid_transition_set_add(&black_and_white_only, squid_transition_index(0, 15));
    squid_transition_set_add(&black_and_white_only, squid_transition_index(15, 0));

    for (int mode_index = 0; mode_index < 3; mode_index++) {
        const squid_waveform_phases_t* phases =
            squid_waveform_find_phases(squid_waveform_metalio(), modes[mode_index], 25);
        squid_frame_plan_t all_transitions_plan;
        squid_frame_plan_t black_white_plan;
        CHECK_EQUAL_INT(SQUID_OK, squid_frame_plan_build(phases, NULL, SQUID_PLAN_SKIP_IDLE_LEADING_PHASES,
                                                     &all_transitions_plan));
        CHECK_EQUAL_INT(SQUID_OK, squid_frame_plan_build(phases, &black_and_white_only,
                                                     SQUID_PLAN_SKIP_IDLE_LEADING_PHASES,
                                                     &black_white_plan));
        CHECK(all_transitions_plan.run_count <= all_transitions_plan.waveform_phase_count);
        CHECK(black_white_plan.run_count <= all_transitions_plan.run_count);
        printf("    %-4s %2d phases -> %2d renders (all transitions), %2d renders / %2d frames "
               "(black<->white only)\n",
               mode_names[mode_index], all_transitions_plan.waveform_phase_count,
               all_transitions_plan.run_count, black_white_plan.run_count,
               black_white_plan.total_frames);
    }
}

int main(void) {
    printf("test_plan\n");
    RUN_TEST(test_merges_consecutive_identical_phases);
    RUN_TEST(test_skips_only_leading_idle_phases);
    RUN_TEST(test_all_idle_gives_empty_plan);
    RUN_TEST(test_no_merging_gives_one_run_per_phase);
    RUN_TEST(test_merging_ignores_transitions_not_present);
    RUN_TEST(test_rejects_bad_arguments);
    RUN_TEST(test_report_savings_on_metalio_tables);
    return test_summary();
}
