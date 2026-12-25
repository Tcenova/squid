/*
 * SQUID on-target kernel check and benchmark.
 *
 * 1. Checks that every kernel gives exactly the reference kernel's bytes on
 *    this CPU (random rows, both packings, both hold rules). For the vector
 *    kernel this also confirms that the host's C model of the PIE
 *    instructions matches the silicon.
 * 2. Counts CPU cycles per 1216-pixel row for each kernel.
 * Prints results on the console; touches no display hardware.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <string.h>

#include "esp_cpu.h"
#include "kernels.h"
#include "squid/squid_pixels.h"
#include "squid/squid_metalio_waveforms.h"
#include "sdkconfig.h"

#define ROW_WIDTH 1216

static uint8_t target_row[ROW_WIDTH / 2] __attribute__((aligned(16)));
static uint8_t glass_row[ROW_WIDTH / 2] __attribute__((aligned(16)));
static uint8_t transition_row[ROW_WIDTH] __attribute__((aligned(16)));
static uint8_t reference_row[ROW_WIDTH / 4] __attribute__((aligned(16)));
static uint8_t test_row[ROW_WIDTH / 4] __attribute__((aligned(16)));
static squid_phase_lookup_t lookup;
static squid_phase_tables_t tables;

static uint32_t random_state = 2463534242u;
static uint32_t next_random(void) {
    random_state ^= random_state << 13;
    random_state ^= random_state >> 17;
    random_state ^= random_state << 5;
    return random_state;
}

static void make_rows(int change_percent) {
    for (int byte_index = 0; byte_index < ROW_WIDTH / 2; byte_index++) {
        glass_row[byte_index] = (uint8_t)next_random();
    }
    memcpy(target_row, glass_row, sizeof(target_row));
    for (int pixel_index = 0; pixel_index < ROW_WIDTH; pixel_index++) {
        if ((int)(next_random() % 100) < change_percent) {
            squid_level_set(target_row, pixel_index, (uint8_t)(next_random() & 15));
        }
    }
    squid_build_transition_row(target_row, glass_row, transition_row, ROW_WIDTH);
}

typedef enum {
    KERNEL_DIRECT,             /* squid_render_drive_row_fast: from target + glass rows */
    KERNEL_TRANSITIONS_SCALAR, /* plain C from the transition row */
    KERNEL_TRANSITIONS_VECTOR, /* PIE from the transition row */
    KERNEL_COUNT,
} kernel_t;

static const char* const kernel_names[KERNEL_COUNT] = {"direct (C)", "transitions (C)",
                                                       "transitions (PIE)"};

static void run_kernel(kernel_t kernel) {
    switch (kernel) {
        case KERNEL_DIRECT:
            squid_render_drive_row_fast(&tables, target_row, glass_row, test_row, ROW_WIDTH);
            break;
        case KERNEL_TRANSITIONS_SCALAR:
            squid_render_transitions_scalar(&tables, transition_row, test_row, ROW_WIDTH);
            break;
        case KERNEL_TRANSITIONS_VECTOR:
            squid_render_transitions_vector(&tables, transition_row, test_row,
                                          ROW_WIDTH / SQUID_VECTOR_PIXEL_BLOCK);
            break;
        default:
            break;
    }
}

static void check_kernels(const squid_waveform_phases_t* phases) {
    int mismatches[KERNEL_COUNT] = {0};
    for (int trial = 0; trial < 100; trial++) {
        make_rows((int)(next_random() % 101));
        squid_phase_lookup_build(&lookup, phases,
                               (int)(next_random() % (uint32_t)squid_waveform_phase_count(phases)));
        squid_code_packing_t packing = (squid_code_packing_t)(trial & 1);
        bool hold_unchanged = (trial & 2) != 0;
        squid_phase_tables_build(&tables, &lookup, packing, hold_unchanged);
        squid_render_drive_row(&lookup, transition_row, reference_row, ROW_WIDTH, packing,
                             hold_unchanged);
        for (int kernel = 0; kernel < KERNEL_COUNT; kernel++) {
            memset(test_row, 0x5A, sizeof(test_row));
            run_kernel((kernel_t)kernel);
            if (memcmp(reference_row, test_row, sizeof(test_row)) != 0) mismatches[kernel]++;
        }
    }
    for (int kernel = 0; kernel < KERNEL_COUNT; kernel++) {
        printf("check %-18s: %s (%d of 100 rows differ)\n", kernel_names[kernel],
               mismatches[kernel] ? "FAIL" : "ok", mismatches[kernel]);
    }
}

static uint32_t cycles_per_row(kernel_t kernel) {
    const int repetitions = 200;
    uint32_t start = esp_cpu_get_cycle_count();
    for (int repetition = 0; repetition < repetitions; repetition++) run_kernel(kernel);
    return (esp_cpu_get_cycle_count() - start) / repetitions;
}

static void measure(const squid_waveform_phases_t* phases, int change_percent) {
    make_rows(change_percent);
    squid_phase_lookup_build(&lookup, phases, 30);
    squid_phase_tables_build(&tables, &lookup, SQUID_PACKING_FIRST_PIXEL_HIGH_BITS, true);
    printf("%3d%% of pixels changed:", change_percent);
    for (int kernel = 0; kernel < KERNEL_COUNT; kernel++) {
        uint32_t cycles = cycles_per_row((kernel_t)kernel);
        printf("  %s %lu cycles (%.2f/px)", kernel_names[kernel], (unsigned long)cycles,
               (double)cycles / ROW_WIDTH);
    }
    printf("\n");
}

void run_frame_bench(void); /* frame_bench.c */

void app_main(void) {
    printf("SQUID kernel bench, CPU %d MHz, vector kernel: %s\n",
           CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ, squid_vector_kernel_available() ? "yes" : "no");
    squid_metalio_waveforms_init();
    const squid_waveform_phases_t* gc16 =
        squid_waveform_find_phases(squid_waveform_metalio(), SQUID_MODE_GC16, 25);
    check_kernels(gc16);
    measure(gc16, 100);
    measure(gc16, 20);
    measure(gc16, 2);
    printf("row scan time at 17 us/line = %d cycles\n", 17 * CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
    run_frame_bench();
}
