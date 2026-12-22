/*
 * On-chip measurement of the panel signals, without a logic analyzer.
 *
 * The scan backend keeps every control pin's input enabled, so other
 * peripherals can read back what the pins actually output:
 *
 *   - pulse counters (PCNT) count edges on XCL, XLE, XSTL, SPV and CKV;
 *   - an MCPWM capture timer (group 1; the scan's CKV timer is in group 0)
 *     time-stamps XLE rising edges and both CKV edges, giving the line period
 *     and where CKV sits inside each line.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "squid/squid_scan.h"

typedef enum {
    SIGNAL_PIXEL_CLOCK,  /* XCL rising edges */
    SIGNAL_LATCH_ENABLE, /* XLE rising edges (one per line) */
    SIGNAL_START_LINE,   /* XSTL falling edges (one per data line) */
    SIGNAL_GATE_START,   /* SPV falling edges (one per frame) */
    SIGNAL_GATE_CLOCK,   /* CKV rising edges (one per line) */
    SIGNAL_COUNT,
} monitored_signal_t;

extern const char* const monitored_signal_names[SIGNAL_COUNT];

typedef struct {
    int edges[SIGNAL_COUNT];
    bool counted[SIGNAL_COUNT]; /* false when no counter was available */
} edge_counts_t;

/* Where CKV sits in the line, over the captured lines. Times in nanoseconds. */
typedef struct {
    int lines_measured;
    int lines_with_one_gate_pulse; /* exactly one CKV rise and one fall */
    uint32_t line_period_min_ns, line_period_max_ns;
    uint32_t gate_rise_after_latch_min_ns, gate_rise_after_latch_max_ns;
    uint32_t gate_fall_before_latch_min_ns, gate_fall_before_latch_max_ns;
    uint32_t capture_resolution_hz;
} gate_timing_report_t;

/* Sets up the counters and the capture channels on the scan pins. Call after
 * squid_scan_create (which routes the pins). */
bool signal_monitor_create(const squid_scan_pins_t* pins);

void signal_monitor_clear_counts(void);
void signal_monitor_read_counts(edge_counts_t* counts_out);

/* Time-stamps edges between begin and end (the first few hundred lines). */
void signal_monitor_capture_begin(void);
void signal_monitor_capture_end(gate_timing_report_t* report_out);

/* One signal edge to put on a timeline. */
typedef struct {
    int gpio;
    bool rising; /* else falling */
    const char* name;
} timeline_signal_t;

/* Runs `run` while time-stamping the first edges of three signals on one
 * capture timer, then prints them merged in time order. */
void signal_monitor_print_timeline(const timeline_signal_t signals[3], void (*run)(void));
