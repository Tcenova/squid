/*
 * squid: VCD (value change dump) trace of the scan signals, host only.
 *
 * Models the LCD RGB-mode scan. Within each line:
 *   XLE (HSYNC) high for the latch-enable clocks, then the back porch, then the
 *   data window with XSTL low and one bus byte per XCL; CKV high from the line
 *   start for gate_clock_high_ns, then low. SPV (VSYNC) is low during line 0.
 * XCL rises at the start of every pixel clock and falls half way through it.
 *
 * SPDX-License-Identifier: MIT
 */
#include <stdio.h>

#include "squid/squid_sim.h"

#define PICOSECONDS_PER_SECOND 1000000000000ull

/* The single-bit signals, in the order they are declared in the file. */
typedef enum {
    SIGNAL_XCL,
    SIGNAL_XSTL,
    SIGNAL_XLE,
    SIGNAL_CKV,
    SIGNAL_SPV,
    SIGNAL_COUNT,
} scan_signal_t;

static const char* const signal_names[SIGNAL_COUNT] = {"XCL", "XSTL", "XLE", "CKV", "SPV"};
/* VCD identifier codes: one printable character per signal. */
static const char signal_codes[SIGNAL_COUNT] = {'c', 's', 'l', 'k', 'v'};
static const char data_bus_code = 'd';

/* Writes the VCD header: timescale and one variable per signal, plus the data bus. */
static void write_header(FILE* file) {
    fprintf(file, "$timescale 1ps $end\n$scope module epd $end\n");
    for (int signal = 0; signal < SIGNAL_COUNT; signal++) {
        fprintf(file, "$var wire 1 %c %s $end\n", signal_codes[signal], signal_names[signal]);
    }
    fprintf(file, "$var wire 8 %c D $end\n$upscope $end\n$enddefinitions $end\n", data_bus_code);
}

/* Writes a value change of the 8-bit data bus. */
static void write_bus_value(FILE* file, uint8_t value) {
    fputc('b', file);
    for (int bit = 7; bit >= 0; bit--) fputc('0' + ((value >> bit) & 1), file);
    fprintf(file, " %c\n", data_bus_code);
}

squid_err_t squid_vcd_write_scan(const char* path, const squid_scan_timing_t* timing,
                             int lead_in_lines, const uint8_t* const* drive_rows, int row_count,
                             int line_count) {
    if (!path || !timing || !timing->pixel_clock_hz || line_count <= 0) return SQUID_ERR_ARG;
    FILE* file = fopen(path, "w");
    if (!file) return SQUID_ERR_IO;
    write_header(file);

    const uint64_t clock_period_ps = PICOSECONDS_PER_SECOND / timing->pixel_clock_hz;
    const uint32_t data_start_clock = timing->latch_enable_clocks + timing->back_porch_clocks;
    const uint32_t data_end_clock = data_start_clock + timing->data_clocks;

    int previous_level[SIGNAL_COUNT] = {-1, -1, -1, -1, -1}; /* -1 forces the first write */
    int previous_bus_value = -1;

    for (int line = 0; line < line_count; line++) {
        int data_row = line - lead_in_lines;
        bool line_has_data = drive_rows && data_row >= 0 && data_row < row_count;
        const uint8_t* row_data = line_has_data ? drive_rows[data_row] : NULL;

        for (uint32_t clock_in_line = 0; clock_in_line < timing->line_clocks; clock_in_line++) {
            uint64_t clock_start_ps =
                ((uint64_t)line * timing->line_clocks + clock_in_line) * clock_period_ps;
            uint64_t ns_since_line_start = (uint64_t)clock_in_line * clock_period_ps / 1000;
            bool in_data_window = clock_in_line >= data_start_clock && clock_in_line < data_end_clock;

            int level[SIGNAL_COUNT];
            level[SIGNAL_XCL] = 1;
            level[SIGNAL_XLE] = clock_in_line < timing->latch_enable_clocks;
            level[SIGNAL_XSTL] = !(in_data_window && line_has_data); /* active low */
            level[SIGNAL_CKV] = ns_since_line_start < timing->gate_clock_high_ns;
            level[SIGNAL_SPV] = line != 0; /* active low during the first line */
            int bus_value =
                (line_has_data && in_data_window) ? row_data[clock_in_line - data_start_clock] : 0;

            fprintf(file, "#%llu\n1%c\n", (unsigned long long)clock_start_ps,
                    signal_codes[SIGNAL_XCL]);
            for (int signal = SIGNAL_XSTL; signal < SIGNAL_COUNT; signal++) {
                if (level[signal] != previous_level[signal]) {
                    fprintf(file, "%d%c\n", level[signal], signal_codes[signal]);
                    previous_level[signal] = level[signal];
                }
            }
            if (bus_value != previous_bus_value) {
                write_bus_value(file, (uint8_t)bus_value);
                previous_bus_value = bus_value;
            }
            fprintf(file, "#%llu\n0%c\n", (unsigned long long)(clock_start_ps + clock_period_ps / 2),
                    signal_codes[SIGNAL_XCL]);
        }
    }
    bool closed_cleanly = fclose(file) == 0;
    return closed_cleanly ? SQUID_OK : SQUID_ERR_IO;
}
