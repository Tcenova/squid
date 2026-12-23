/*
 * waveform_report: print what a waveform table does to each grey level.
 *
 * For a chosen start level, prints one line per target level with the drive
 * sequence over the phases, run-length encoded ("B5" = five frames pushing
 * toward black, "W3" = three toward white, "-2" = two frames of hold), and
 * the totals. Used to compare the Metalio GC16 table with epdiy's ED047TC2
 * tables at each temperature range, and to see how evenly the 16 levels are
 * spaced in drive.
 *
 * Usage: waveform_report [start_level]   (default 15: from white, which is
 * what a picture drawn after a clear to white starts from)
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>
#include <stdlib.h>

#include "boards/common/display/epdiy/epd_internals.h"
#include "squid/squid_types.h"
#include "squid/squid_waveform.h"
#include "squid/squid_epdiy_waveforms.h"
#include "squid/squid_metalio_waveforms.h"

/* Mode numbers in epdiy tables: 1 = DU, 2 = GC16, 5 = GL16. */
#define TABLE_MODE_GC16 2

typedef struct {
    int black_frames; /* frames pushing toward black */
    int white_frames; /* frames pushing toward white */
    int last_drive_phase; /* last phase that is not hold, -1 if none */
    char sequence[256];
} level_drive_t;

/* Counts the pushes of one transition and writes its phase sequence as text. */
static void describe_transition(const squid_waveform_phases_t* phases, uint8_t start_level,
                                uint8_t target_level, level_drive_t* drive_out) {
    drive_out->black_frames = 0;
    drive_out->white_frames = 0;
    drive_out->last_drive_phase = -1;
    int phase_count = squid_waveform_phase_count(phases);
    char run_symbol = 0;
    int run_length = 0;
    size_t written = 0;
    drive_out->sequence[0] = 0;
    for (int phase = 0; phase <= phase_count; phase++) {
        char symbol = 0; /* 0 = end */
        if (phase < phase_count) {
            uint8_t code = squid_waveform_drive_code(phases, phase, start_level, target_level);
            symbol = code == SQUID_DRIVE_TOWARD_BLACK   ? 'B'
                     : code == SQUID_DRIVE_TOWARD_WHITE ? 'W'
                     : code == 3                      ? '?'
                                                      : '-';
            if (code == SQUID_DRIVE_TOWARD_BLACK) drive_out->black_frames++;
            if (code == SQUID_DRIVE_TOWARD_WHITE) drive_out->white_frames++;
            if (code == SQUID_DRIVE_TOWARD_BLACK || code == SQUID_DRIVE_TOWARD_WHITE) {
                drive_out->last_drive_phase = phase;
            }
        }
        if (symbol == run_symbol) {
            run_length++;
            continue;
        }
        if (run_length > 0 && written < sizeof(drive_out->sequence) - 8) {
            written += (size_t)snprintf(drive_out->sequence + written,
                                        sizeof(drive_out->sequence) - written, "%c%d ", run_symbol,
                                        run_length);
        }
        run_symbol = symbol;
        run_length = 1;
    }
}

/* Prints one table's transitions from `start_level` to every level. */
static void report_table(const char* name, const squid_waveform_phases_t* phases,
                         uint8_t start_level) {
    if (!phases) {
        printf("%s: no table\n", name);
        return;
    }
    printf("\n%s: %d phases, from level %u to each level "
           "(B = toward black, W = toward white, - = hold)\n",
           name, squid_waveform_phase_count(phases), start_level);
    printf("  to  black white  net(W-B) last  sequence\n");
    for (uint8_t target = 0; target < SQUID_LEVEL_COUNT; target++) {
        level_drive_t drive;
        describe_transition(phases, start_level, target, &drive);
        printf("  %2u  %5d %5d  %+7d  %4d  %s\n", target, drive.black_frames, drive.white_frames,
               drive.white_frames - drive.black_frames, drive.last_drive_phase, drive.sequence);
    }
}

int main(int argument_count, char** arguments) {
    uint8_t start_level = argument_count > 1 ? (uint8_t)atoi(arguments[1]) : SQUID_LEVEL_WHITE;
    squid_metalio_waveforms_init();

    report_table("Metalio MY_WAVEFORM GC16 (single range 0..50 C)",
                 squid_waveform_find_phases(squid_waveform_metalio(), TABLE_MODE_GC16, 25), start_level);

    /* epdiy ED047TC2: walk the mode's ranges directly, so the report does
     * not depend on how the interval list maps to them. */
    const EpdWaveform* epdiy = squid_waveform_epdiy_ED047TC2();
    printf("\nepdiy ED047TC2: num_temp_ranges %d; interval list:", epdiy->num_temp_ranges);
    for (int index = 0; index < 14; index++) {
        printf(" [%d,%d)", epdiy->temp_intervals[index].min, epdiy->temp_intervals[index].max);
    }
    printf("\n");
    for (int mode_index = 0; mode_index < epdiy->num_modes; mode_index++) {
        const EpdWaveformMode* mode = epdiy->mode_data[mode_index];
        if (mode->type != TABLE_MODE_GC16) continue;
        for (int range = 0; range < mode->temp_ranges; range++) {
            char name[96];
            snprintf(name, sizeof(name), "epdiy ED047TC2 GC16 range %d (interval list entry %d: [%d,%d) C)",
                     range, range, epdiy->temp_intervals[range].min, epdiy->temp_intervals[range].max);
            report_table(name, mode->range_data[range], start_level);
        }
    }
    return 0;
}
