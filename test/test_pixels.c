/*
 * squid tests: row kernels (src/core/pixels.c).
 *
 * Besides checking each kernel against a direct per-pixel computation, the
 * packing is checked against the word-at-a-time formula the existing drivers
 * use (freeink-epdiy src/output_common/lut.c, lookup_pixels_in_VE_LUT), so
 * squid's bytes on the bus match what working firmware sends.
 *
 * SPDX-License-Identifier: MIT
 */
#include <string.h>

#include "squid/squid_pixels.h"
#include "squid_metalio_tables.h"
#include "test_framework.h"

#define ROW_WIDTH 1216 /* the Metalio panel's row length */

static void fill_random_levels(uint8_t* row, int width) {
    for (int byte_index = 0; byte_index < width / 2; byte_index++) {
        row[byte_index] = (uint8_t)test_random();
    }
}

static void test_transition_row_matches_per_pixel_levels(void) {
    uint8_t target_row[ROW_WIDTH / 2];
    uint8_t glass_row[ROW_WIDTH / 2];
    uint8_t transition_row[ROW_WIDTH];
    fill_random_levels(target_row, ROW_WIDTH);
    fill_random_levels(glass_row, ROW_WIDTH);

    bool any_change = squid_build_transition_row(target_row, glass_row, transition_row, ROW_WIDTH);
    CHECK(any_change);
    int mismatches = 0;
    for (int pixel_index = 0; pixel_index < ROW_WIDTH; pixel_index++) {
        uint8_t expected = (uint8_t)((squid_level_get(target_row, pixel_index) << 4) |
                                     squid_level_get(glass_row, pixel_index));
        if (transition_row[pixel_index] != expected) mismatches++;
    }
    CHECK_EQUAL_INT(0, mismatches);

    CHECK(!squid_build_transition_row(glass_row, glass_row, transition_row, ROW_WIDTH));
}

static void test_level_get_and_set_use_low_nibble_for_even_pixels(void) {
    uint8_t row[2] = {0, 0};
    squid_level_set(row, 0, 0x3);
    squid_level_set(row, 1, 0xA);
    squid_level_set(row, 2, 0xF);
    CHECK_EQUAL_INT(0xA3, row[0]);
    CHECK_EQUAL_INT(0x0F, row[1]);
    CHECK_EQUAL_INT(0xA, squid_level_get(row, 1));
}

static void test_phase_lookup_matches_table(void) {
    squid_metalio_waveforms_init();
    const squid_waveform_phases_t* phases =
        squid_waveform_find_phases(squid_waveform_metalio(), SQUID_MODE_GC16, 25);
    CHECK(phases != NULL);
    int mismatches = 0;
    for (int phase_index = 0; phase_index < squid_waveform_phase_count(phases); phase_index++) {
        squid_phase_lookup_t lookup;
        squid_phase_lookup_build(&lookup, phases, phase_index);
        for (int target_level = 0; target_level < 16; target_level++) {
            for (int current_level = 0; current_level < 16; current_level++) {
                uint8_t from_table = squid_waveform_drive_code(phases, phase_index,
                                                             (uint8_t)current_level,
                                                             (uint8_t)target_level);
                uint8_t from_lookup = lookup.drive_code[(target_level << 4) | current_level];
                if (from_table != from_lookup) mismatches++;
            }
        }
    }
    CHECK_EQUAL_INT(0, mismatches);
}

/* A lookup table with every transition mapped to a pseudo-random code 0..2. */
static void build_random_lookup(squid_phase_lookup_t* lookup) {
    for (int transition = 0; transition < 256; transition++) {
        lookup->drive_code[transition] = (uint8_t)(test_random() % 3);
    }
}

static void test_render_row_matches_per_pixel_codes(void) {
    squid_phase_lookup_t lookup;
    build_random_lookup(&lookup);
    uint8_t transition_row[ROW_WIDTH];
    for (int pixel_index = 0; pixel_index < ROW_WIDTH; pixel_index++) {
        transition_row[pixel_index] = (uint8_t)test_random();
    }
    /* Include some unchanged pixels so the hold rule is exercised. */
    for (int pixel_index = 0; pixel_index < ROW_WIDTH; pixel_index += 7) {
        transition_row[pixel_index] = squid_transition_index(5, 5);
    }

    const squid_code_packing_t packings[] = {SQUID_PACKING_FIRST_PIXEL_LOW_BITS,
                                           SQUID_PACKING_FIRST_PIXEL_HIGH_BITS};
    for (int packing_index = 0; packing_index < 2; packing_index++) {
        for (int hold_unchanged = 0; hold_unchanged <= 1; hold_unchanged++) {
            uint8_t drive_row[ROW_WIDTH / 4];
            squid_render_drive_row(&lookup, transition_row, drive_row, ROW_WIDTH,
                                 packings[packing_index], hold_unchanged != 0);
            int mismatches = 0;
            for (int pixel_index = 0; pixel_index < ROW_WIDTH; pixel_index++) {
                uint8_t transition_index = transition_row[pixel_index];
                bool unchanged = (transition_index >> 4) == (transition_index & 15);
                uint8_t expected = (hold_unchanged && unchanged) ? SQUID_DRIVE_HOLD
                                                                 : lookup.drive_code[transition_index];
                if (squid_drive_code_get(drive_row, pixel_index, packings[packing_index]) != expected) {
                    mismatches++;
                }
            }
            CHECK_EQUAL_INT(0, mismatches);
        }
    }
}

/*
 * The word-at-a-time formula from freeink-epdiy lookup_pixels_in_VE_LUT,
 * rewritten with a plain 256-entry table. `four_transitions` holds four
 * consecutive transition indices loaded as a little-endian 32-bit word.
 */
static uint8_t existing_driver_pack(uint32_t four_transitions, const uint8_t* drive_codes,
                                    bool esp32s31_order) {
    uint8_t pixel0 = drive_codes[four_transitions & 0xFF];
    uint8_t pixel1 = drive_codes[(four_transitions >> 8) & 0xFF];
    uint8_t pixel2 = drive_codes[(four_transitions >> 16) & 0xFF];
    uint8_t pixel3 = drive_codes[four_transitions >> 24];
    if (esp32s31_order) {
        return (uint8_t)(pixel0 << 6 | pixel1 << 4 | pixel2 << 2 | pixel3);
    }
    return (uint8_t)(pixel3 << 6 | pixel2 << 4 | pixel1 << 2 | pixel0);
}

static void test_packing_matches_existing_drivers(void) {
    squid_phase_lookup_t lookup;
    build_random_lookup(&lookup);
    uint8_t transition_row[ROW_WIDTH];
    for (int pixel_index = 0; pixel_index < ROW_WIDTH; pixel_index++) {
        transition_row[pixel_index] = (uint8_t)test_random();
    }
    uint8_t low_bits_row[ROW_WIDTH / 4];
    uint8_t high_bits_row[ROW_WIDTH / 4];
    squid_render_drive_row(&lookup, transition_row, low_bits_row, ROW_WIDTH,
                         SQUID_PACKING_FIRST_PIXEL_LOW_BITS, false);
    squid_render_drive_row(&lookup, transition_row, high_bits_row, ROW_WIDTH,
                         SQUID_PACKING_FIRST_PIXEL_HIGH_BITS, false);
    int mismatches = 0;
    for (int byte_index = 0; byte_index < ROW_WIDTH / 4; byte_index++) {
        const uint8_t* four = &transition_row[byte_index * 4];
        uint32_t word = (uint32_t)four[0] | (uint32_t)four[1] << 8 | (uint32_t)four[2] << 16 |
                        (uint32_t)four[3] << 24;
        if (low_bits_row[byte_index] != existing_driver_pack(word, lookup.drive_code, false)) {
            mismatches++;
        }
        if (high_bits_row[byte_index] != existing_driver_pack(word, lookup.drive_code, true)) {
            mismatches++;
        }
    }
    CHECK_EQUAL_INT(0, mismatches);
}

static void test_render_row_reports_whether_anything_is_driven(void) {
    squid_phase_lookup_t all_hold;
    memset(&all_hold, 0, sizeof(all_hold));
    uint8_t transition_row[16];
    memset(transition_row, squid_transition_index(0, 15), sizeof(transition_row));
    uint8_t drive_row[4];
    CHECK(!squid_render_drive_row(&all_hold, transition_row, drive_row, 16,
                                SQUID_PACKING_FIRST_PIXEL_LOW_BITS, true));
    all_hold.drive_code[squid_transition_index(0, 15)] = SQUID_DRIVE_TOWARD_BLACK;
    CHECK(squid_render_drive_row(&all_hold, transition_row, drive_row, 16,
                               SQUID_PACKING_FIRST_PIXEL_LOW_BITS, true));
    CHECK_EQUAL_INT(0x55, drive_row[0]); /* four black pushes: 01 01 01 01 */
}

static void test_expand_1bit_row(void) {
    const uint8_t source_row[1] = {0x81}; /* bits 7 and 0 set */
    uint8_t expanded_row[4];

    squid_expand_1bit_row(source_row, expanded_row, 8, true, true);
    CHECK_EQUAL_INT(SQUID_LEVEL_WHITE, squid_level_get(expanded_row, 0));
    CHECK_EQUAL_INT(SQUID_LEVEL_BLACK, squid_level_get(expanded_row, 1));
    CHECK_EQUAL_INT(SQUID_LEVEL_WHITE, squid_level_get(expanded_row, 7));

    squid_expand_1bit_row(source_row, expanded_row, 8, false, false);
    CHECK_EQUAL_INT(SQUID_LEVEL_BLACK, squid_level_get(expanded_row, 0));
    CHECK_EQUAL_INT(SQUID_LEVEL_WHITE, squid_level_get(expanded_row, 1));
}


/*
 * The optimized kernel must give exactly the reference kernel's bytes, for
 * both packings, both hold rules, and rows where only some pixels change.
 */
static void test_fast_kernel_matches_reference(void) {
    squid_metalio_waveforms_init();
    const squid_waveform_phases_t* phases =
        squid_waveform_find_phases(squid_waveform_metalio(), SQUID_MODE_GC16, 25);
    static uint8_t target_row[ROW_WIDTH / 2] __attribute__((aligned(4)));
    static uint8_t glass_row[ROW_WIDTH / 2] __attribute__((aligned(4)));
    static uint8_t transition_row[ROW_WIDTH];
    static uint8_t reference_row[ROW_WIDTH / 4];
    static uint8_t fast_row[ROW_WIDTH / 4] __attribute__((aligned(4)));
    const squid_code_packing_t packings[] = {SQUID_PACKING_FIRST_PIXEL_LOW_BITS,
                                           SQUID_PACKING_FIRST_PIXEL_HIGH_BITS};
    int mismatched_rows = 0;
    int return_value_mismatches = 0;

    for (int trial = 0; trial < 200; trial++) {
        fill_random_levels(glass_row, ROW_WIDTH);
        memcpy(target_row, glass_row, sizeof(target_row));
        /* Change a random fraction of the pixels, from none to all. */
        int change_one_in = 1 + (int)(test_random() % 16);
        for (int pixel_index = 0; pixel_index < ROW_WIDTH; pixel_index++) {
            if (trial % 10 == 0) break; /* every tenth row: no change at all */
            if (test_random() % (unsigned)change_one_in == 0) {
                squid_level_set(target_row, pixel_index, (uint8_t)(test_random() & 15));
            }
        }
        int phase_index = (int)(test_random() % (unsigned)squid_waveform_phase_count(phases));
        squid_phase_lookup_t lookup;
        squid_phase_lookup_build(&lookup, phases, phase_index);
        squid_build_transition_row(target_row, glass_row, transition_row, ROW_WIDTH);

        for (int packing_index = 0; packing_index < 2; packing_index++) {
            for (int hold_unchanged = 0; hold_unchanged <= 1; hold_unchanged++) {
                squid_phase_tables_t tables;
                squid_phase_tables_build(&tables, &lookup, packings[packing_index], hold_unchanged);
                bool reference_any = squid_render_drive_row(&lookup, transition_row, reference_row,
                                                          ROW_WIDTH, packings[packing_index],
                                                          hold_unchanged);
                bool fast_any = squid_render_drive_row_fast(&tables, target_row, glass_row, fast_row,
                                                          ROW_WIDTH);
                if (memcmp(reference_row, fast_row, sizeof(fast_row)) != 0) mismatched_rows++;
                if (reference_any != fast_any) return_value_mismatches++;
            }
        }
    }
    CHECK_EQUAL_INT(0, mismatched_rows);
    CHECK_EQUAL_INT(0, return_value_mismatches);
}

static void test_phase_tables_list_driven_transitions(void) {
    squid_phase_lookup_t lookup;
    memset(&lookup, 0, sizeof(lookup));
    lookup.drive_code[squid_transition_index(0, 15)] = SQUID_DRIVE_TOWARD_BLACK;
    lookup.drive_code[squid_transition_index(7, 7)] = SQUID_DRIVE_TOWARD_WHITE;
    squid_phase_tables_t tables;

    squid_phase_tables_build(&tables, &lookup, SQUID_PACKING_FIRST_PIXEL_LOW_BITS, true);
    CHECK(squid_transition_set_contains(&tables.driven_transitions, squid_transition_index(0, 15)));
    CHECK(!squid_transition_set_contains(&tables.driven_transitions, squid_transition_index(7, 7)));

    squid_phase_tables_build(&tables, &lookup, SQUID_PACKING_FIRST_PIXEL_LOW_BITS, false);
    CHECK(squid_transition_set_contains(&tables.driven_transitions, squid_transition_index(7, 7)));
}

/*
 * The transition-buffer kernels (plain C, vector, and the span dispatcher
 * that mixes them) must match the reference kernel exactly.
 */
static void test_transition_kernels_match_reference(void) {
    squid_metalio_waveforms_init();
    const squid_waveform_phases_t* phases =
        squid_waveform_find_phases(squid_waveform_metalio(), SQUID_MODE_GL16, 25);
    static uint8_t transition_row[ROW_WIDTH] __attribute__((aligned(16)));
    static uint8_t reference_row[ROW_WIDTH / 4];
    static uint8_t scalar_row[ROW_WIDTH / 4] __attribute__((aligned(16)));
    static uint8_t vector_row[ROW_WIDTH / 4] __attribute__((aligned(16)));
    static uint8_t span_row[ROW_WIDTH / 4] __attribute__((aligned(16)));
    const squid_code_packing_t packings[] = {SQUID_PACKING_FIRST_PIXEL_LOW_BITS,
                                           SQUID_PACKING_FIRST_PIXEL_HIGH_BITS};
    int scalar_mismatches = 0;
    int vector_mismatches = 0;
    int span_mismatches = 0;
    printf("    vector kernel in this build: %s\n",
           squid_vector_kernel_available() ? "yes" : "no (plain C fallback)");

    for (int trial = 0; trial < 100; trial++) {
        for (int pixel_index = 0; pixel_index < ROW_WIDTH; pixel_index++) {
            transition_row[pixel_index] = (uint8_t)test_random();
        }
        squid_phase_lookup_t lookup;
        squid_phase_lookup_build(&lookup, phases,
                               (int)(test_random() % (unsigned)squid_waveform_phase_count(phases)));
        int packing_index = trial & 1;
        bool hold_unchanged = (trial & 2) != 0;
        squid_phase_tables_t tables;
        squid_phase_tables_build(&tables, &lookup, packings[packing_index], hold_unchanged);
        squid_render_drive_row(&lookup, transition_row, reference_row, ROW_WIDTH,
                             packings[packing_index], hold_unchanged);

        squid_render_transitions_scalar(&tables, transition_row, scalar_row, ROW_WIDTH);
        if (memcmp(reference_row, scalar_row, sizeof(scalar_row)) != 0) scalar_mismatches++;

        squid_render_transitions_vector(&tables, transition_row, vector_row,
                                      ROW_WIDTH / SQUID_VECTOR_PIXEL_BLOCK);
        if (memcmp(reference_row, vector_row, sizeof(vector_row)) != 0) vector_mismatches++;

        /* A random span; bytes outside it must stay untouched. */
        int first_pixel = (int)(test_random() % (ROW_WIDTH / 8)) * 8;
        int end_pixel = first_pixel + (int)(test_random() % ((ROW_WIDTH - first_pixel) / 8 + 1)) * 8;
        memset(span_row, 0xA5, sizeof(span_row));
        squid_render_transitions_span(&tables, transition_row, span_row, first_pixel, end_pixel);
        for (int byte_index = 0; byte_index < ROW_WIDTH / 4; byte_index++) {
            bool inside = byte_index >= first_pixel / 4 && byte_index < end_pixel / 4;
            uint8_t expected = inside ? reference_row[byte_index] : 0xA5;
            if (span_row[byte_index] != expected) {
                span_mismatches++;
                break;
            }
        }
    }
    CHECK_EQUAL_INT(0, scalar_mismatches);
    CHECK_EQUAL_INT(0, vector_mismatches);
    CHECK_EQUAL_INT(0, span_mismatches);
}

/* The vector transition builder must match the plain C one, for whole rows
 * and for a run of blocks in the middle of a row. */
static void test_vector_transition_builder_matches_reference(void) {
    static uint8_t target_row[ROW_WIDTH / 2] __attribute__((aligned(16)));
    static uint8_t glass_row[ROW_WIDTH / 2] __attribute__((aligned(16)));
    static uint8_t reference_row[ROW_WIDTH];
    static uint8_t vector_row[ROW_WIDTH] __attribute__((aligned(16)));
    const int block_count = ROW_WIDTH / SQUID_VECTOR_PIXEL_BLOCK;
    int whole_row_mismatches = 0;
    int partial_mismatches = 0;
    for (int trial = 0; trial < 50; trial++) {
        fill_random_levels(target_row, ROW_WIDTH);
        fill_random_levels(glass_row, ROW_WIDTH);
        squid_build_transition_row(target_row, glass_row, reference_row, ROW_WIDTH);
        squid_transitions_from_images_vector(target_row, glass_row, vector_row, block_count);
        if (memcmp(reference_row, vector_row, sizeof(vector_row)) != 0) whole_row_mismatches++;

        int first_block = (int)(test_random() % (unsigned)block_count);
        int run_blocks = (int)(test_random() % (unsigned)(block_count - first_block)) + 1;
        memset(vector_row, 0xA5, sizeof(vector_row));
        squid_transitions_from_images_vector(target_row + first_block * SQUID_VECTOR_PIXEL_BLOCK / 2,
                                           glass_row + first_block * SQUID_VECTOR_PIXEL_BLOCK / 2,
                                           vector_row + first_block * SQUID_VECTOR_PIXEL_BLOCK,
                                           run_blocks);
        for (int pixel_index = 0; pixel_index < ROW_WIDTH; pixel_index++) {
            int block = pixel_index / SQUID_VECTOR_PIXEL_BLOCK;
            bool inside = block >= first_block && block < first_block + run_blocks;
            uint8_t expected = inside ? reference_row[pixel_index] : 0xA5;
            if (vector_row[pixel_index] != expected) {
                partial_mismatches++;
                break;
            }
        }
    }
    CHECK_EQUAL_INT(0, whole_row_mismatches);
    CHECK_EQUAL_INT(0, partial_mismatches);
}

int main(void) {
    printf("test_pixels\n");
    RUN_TEST(test_transition_row_matches_per_pixel_levels);
    RUN_TEST(test_level_get_and_set_use_low_nibble_for_even_pixels);
    RUN_TEST(test_phase_lookup_matches_table);
    RUN_TEST(test_render_row_matches_per_pixel_codes);
    RUN_TEST(test_packing_matches_existing_drivers);
    RUN_TEST(test_render_row_reports_whether_anything_is_driven);
    RUN_TEST(test_expand_1bit_row);
    RUN_TEST(test_fast_kernel_matches_reference);
    RUN_TEST(test_phase_tables_list_driven_transitions);
    RUN_TEST(test_transition_kernels_match_reference);
    RUN_TEST(test_vector_transition_builder_matches_reference);
    return test_summary();
}
