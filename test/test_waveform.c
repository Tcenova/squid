/*
 * squid tests: waveform table access (src/core/waveform.c).
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_waveform.h"
#include "squid/squid_epdiy_waveforms.h"
#include "squid/squid_metalio_waveforms.h"
#include "test_framework.h"
#include "synthetic_waveforms.h"

/* Defined, without a header, by the vendored file (src/waveforms/epdiy_tables.c compiles it). */
extern const EpdWaveformPhases epd_wp_ED047TC2_2_5, epd_wp_ED047TC2_2_6, epd_wp_ED047TC2_2_7, epd_wp_ED047TC2_2_8,
    epd_wp_ED047TC2_2_9, epd_wp_ED047TC2_2_10, epd_wp_ED047TC2_2_11;

static void test_metalio_default_set_has_expected_modes(void) {
    squid_metalio_waveforms_init();
    const squid_waveform_t* waveform = squid_waveform_metalio();
    const int expected_modes[] = {SQUID_MODE_DU, SQUID_MODE_GC16, SQUID_MODE_GL16};
    for (int mode_index = 0; mode_index < 3; mode_index++) {
        const squid_waveform_phases_t* phases =
            squid_waveform_find_phases(waveform, expected_modes[mode_index], 25);
        CHECK(phases != NULL);
        int phase_count = squid_waveform_phase_count(phases);
        CHECK(phase_count > 0 && phase_count <= 256);
        CHECK_EQUAL_INT(-1, squid_waveform_phase_time(phases, 0)); /* uniform frames */
        printf("    mode %d: %d phases\n", expected_modes[mode_index], phase_count);
    }
    CHECK(squid_waveform_find_phases(waveform, SQUID_MODE_A2, 25) == NULL);
}

static void test_metalio_variants_are_present(void) {
    squid_metalio_waveforms_init();
    CHECK(squid_waveform_metalio_fast() != NULL);
    CHECK(squid_waveform_metalio_short_du() != NULL);
    CHECK(squid_waveform_metalio_gray8() != NULL);
    CHECK(squid_waveform_find_phases(squid_waveform_epdiy_ED047TC2(), SQUID_MODE_GC16, 25) != NULL);
}

static void test_temperature_picks_containing_range_else_nearest(void) {
    test_waveform_t synthetic;
    test_waveform_init(&synthetic, SQUID_MODE_GC16, 3, 1); /* ranges [0,5) [5,10) [10,15] */
    const squid_waveform_t* waveform = test_waveform_get(&synthetic);
    struct {
        int temperature_celsius;
        int expected_range;
    } cases[] = {{-3, 0}, {0, 0}, {4, 0}, {5, 1}, {7, 1}, {10, 2}, {15, 2}, {40, 2}};
    for (size_t case_index = 0; case_index < sizeof(cases) / sizeof(cases[0]); case_index++) {
        const squid_waveform_phases_t* phases =
            squid_waveform_find_phases(waveform, SQUID_MODE_GC16, cases[case_index].temperature_celsius);
        CHECK(phases == (const squid_waveform_phases_t*)&synthetic.phases[cases[case_index].expected_range]);
    }
}

/* epdiy's ED047TC2 tables are numbered by temperature range, 5 (15-18 °C) to
 * 11 (33-38 °C): each temperature must get the table made for it. */
static void test_ed047tc2_tables_match_their_temperatures(void) {
    const squid_waveform_t* waveform = squid_waveform_epdiy_ED047TC2();
    const struct {
        int temperature_celsius;
        const EpdWaveformPhases* expected;
    } cases[] = {
        {0, &epd_wp_ED047TC2_2_5},   {15, &epd_wp_ED047TC2_2_5},  {17, &epd_wp_ED047TC2_2_5},
        {18, &epd_wp_ED047TC2_2_6},  {23, &epd_wp_ED047TC2_2_7},  {25, &epd_wp_ED047TC2_2_8},
        {27, &epd_wp_ED047TC2_2_9},  {32, &epd_wp_ED047TC2_2_10}, {33, &epd_wp_ED047TC2_2_11},
        {38, &epd_wp_ED047TC2_2_11}, {50, &epd_wp_ED047TC2_2_11},
    };
    for (size_t case_index = 0; case_index < sizeof(cases) / sizeof(cases[0]); case_index++) {
        CHECK(squid_waveform_find_phases(waveform, SQUID_MODE_GC16, cases[case_index].temperature_celsius) ==
              cases[case_index].expected);
    }
}

/* The tables with per-phase times, which the engine refuses, are the ones
 * squid_epdiy_waveforms.h lists. */
static void test_tables_with_phase_times_are_the_documented_ones(void) {
    const int modes[] = {SQUID_MODE_DU, SQUID_MODE_GC16, SQUID_MODE_GL16};
    for (int mode_index = 0; mode_index < 3; mode_index++) {
        int mode = modes[mode_index];
        for (int celsius = 0; celsius <= 50; celsius++) {
            const squid_waveform_phases_t* phases =
                squid_waveform_find_phases(squid_waveform_epdiy_ED047TC2(), mode, celsius);
            bool documented = (mode == SQUID_MODE_GL16 && celsius >= 24 && celsius <= 26) ||
                              (mode == SQUID_MODE_GC16 && celsius >= 33);
            CHECK((squid_waveform_phase_time(phases, 0) >= 0) == documented);
            phases = squid_waveform_find_phases(squid_waveform_epdiy_ED047TC1(), mode, celsius);
            CHECK(squid_waveform_phase_time(phases, 0) >= 0);
        }
    }
}

static void test_mode_flags_in_upper_bits_are_ignored(void) {
    test_waveform_t synthetic;
    test_waveform_init(&synthetic, SQUID_MODE_GC16, 1, 1);
    CHECK(squid_waveform_find_phases(test_waveform_get(&synthetic), SQUID_MODE_GC16 | 0x400, 20) !=
          NULL);
}

static void test_drive_code_reads_what_was_written(void) {
    test_waveform_t synthetic;
    test_waveform_init(&synthetic, SQUID_MODE_GC16, 1, 3);
    for (int phase_index = 0; phase_index < 3; phase_index++) {
        for (int target_level = 0; target_level < 16; target_level++) {
            for (int current_level = 0; current_level < 16; current_level++) {
                uint8_t drive_code = (uint8_t)((phase_index + target_level * 3 + current_level) % 3);
                test_waveform_set(&synthetic, 0, phase_index, (uint8_t)current_level,
                                  (uint8_t)target_level, drive_code);
            }
        }
    }
    const squid_waveform_phases_t* phases =
        squid_waveform_find_phases(test_waveform_get(&synthetic), SQUID_MODE_GC16, 0);
    int mismatches = 0;
    for (int phase_index = 0; phase_index < 3; phase_index++) {
        for (int target_level = 0; target_level < 16; target_level++) {
            for (int current_level = 0; current_level < 16; current_level++) {
                uint8_t expected = (uint8_t)((phase_index + target_level * 3 + current_level) % 3);
                if (squid_waveform_drive_code(phases, phase_index, (uint8_t)current_level,
                                            (uint8_t)target_level) != expected) {
                    mismatches++;
                }
            }
        }
    }
    CHECK_EQUAL_INT(0, mismatches);
}

static void test_phases_drive_alike_respects_transition_set(void) {
    test_waveform_t synthetic;
    test_waveform_init(&synthetic, SQUID_MODE_GC16, 1, 2);
    test_waveform_set_toward_target(&synthetic, 0, 0);
    test_waveform_set_toward_target(&synthetic, 0, 1);
    /* Make the phases differ only for the 3 -> 9 transition. */
    test_waveform_set(&synthetic, 0, 1, 3, 9, SQUID_DRIVE_HOLD);
    const squid_waveform_phases_t* phases =
        squid_waveform_find_phases(test_waveform_get(&synthetic), SQUID_MODE_GC16, 0);

    CHECK(!squid_waveform_phases_drive_alike(phases, 0, 1, NULL));

    squid_transition_set_t transitions;
    squid_transition_set_clear(&transitions);
    squid_transition_set_add(&transitions, squid_transition_index(0, 15));
    CHECK(squid_waveform_phases_drive_alike(phases, 0, 1, &transitions));

    squid_transition_set_add(&transitions, squid_transition_index(9, 3));
    CHECK(!squid_waveform_phases_drive_alike(phases, 0, 1, &transitions));
}

static void test_phase_is_idle(void) {
    test_waveform_t synthetic;
    test_waveform_init(&synthetic, SQUID_MODE_GC16, 1, 2);
    test_waveform_set(&synthetic, 0, 1, 15, 0, SQUID_DRIVE_TOWARD_BLACK);
    const squid_waveform_phases_t* phases =
        squid_waveform_find_phases(test_waveform_get(&synthetic), SQUID_MODE_GC16, 0);

    CHECK(squid_waveform_phase_is_idle(phases, 0, NULL));
    CHECK(!squid_waveform_phase_is_idle(phases, 1, NULL));

    squid_transition_set_t transitions;
    squid_transition_set_clear(&transitions);
    squid_transition_set_add(&transitions, squid_transition_index(15, 0));
    CHECK(squid_waveform_phase_is_idle(phases, 1, &transitions)); /* only 15 -> 0 is driven */
}

int main(void) {
    printf("test_waveform\n");
    RUN_TEST(test_metalio_default_set_has_expected_modes);
    RUN_TEST(test_metalio_variants_are_present);
    RUN_TEST(test_temperature_picks_containing_range_else_nearest);
    RUN_TEST(test_ed047tc2_tables_match_their_temperatures);
    RUN_TEST(test_tables_with_phase_times_are_the_documented_ones);
    RUN_TEST(test_mode_flags_in_upper_bits_are_ignored);
    RUN_TEST(test_drive_code_reads_what_was_written);
    RUN_TEST(test_phases_drive_alike_respects_transition_set);
    RUN_TEST(test_phase_is_idle);
    return test_summary();
}
