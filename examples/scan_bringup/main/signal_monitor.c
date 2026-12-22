/*
 * On-chip measurement of the panel signals. See signal_monitor.h.
 *
 * SPDX-License-Identifier: MIT
 */
#include "signal_monitor.h"

#include <stdio.h>
#include <string.h>

#include "driver/mcpwm_cap.h"
#include "driver/pulse_cnt.h"
#include "esp_attr.h"

const char* const monitored_signal_names[SIGNAL_COUNT] = {"XCL", "XLE", "XSTL", "SPV", "CKV"};

/* The counters wrap at this value and the driver accumulates the wraps. */
#define COUNTER_LIMIT 30000

/* Capture group: the scan's CKV timer uses group 0. */
#define CAPTURE_GROUP 1
#define CAPTURE_RESOLUTION_HZ 80000000u

/* Edges stored per capture window. */
#define MAX_CAPTURED_LINES 400
#define MAX_CAPTURED_GATE_EDGES (2 * MAX_CAPTURED_LINES)

static pcnt_unit_handle_t counters[SIGNAL_COUNT];

typedef struct {
    uint32_t time;
    bool rising;
} gate_edge_t;

static mcpwm_cap_timer_handle_t capture_timer;
static mcpwm_cap_channel_handle_t latch_capture;
static mcpwm_cap_channel_handle_t gate_rise_capture;
static mcpwm_cap_channel_handle_t gate_fall_capture;
static uint32_t capture_resolution_hz;

/* Written by the capture interrupt while `capturing` is set. */
static volatile bool capturing;
static uint32_t latch_times[MAX_CAPTURED_LINES];
static volatile int latch_time_count;
static gate_edge_t gate_edges[MAX_CAPTURED_GATE_EDGES];
static volatile int gate_edge_count;

/* ---- edge counters ---- */

static bool create_counter(monitored_signal_t signal, int gpio_number, bool count_rising) {
    pcnt_unit_config_t unit_config = {
        .group_id = signal < 4 ? 0 : 1, /* four units per counter group */
        .low_limit = -1,
        .high_limit = COUNTER_LIMIT,
        .flags.accum_count = true,
    };
    if (pcnt_new_unit(&unit_config, &counters[signal]) != ESP_OK) {
        counters[signal] = NULL;
        return false;
    }
    pcnt_chan_config_t channel_config = {.edge_gpio_num = gpio_number, .level_gpio_num = -1};
    pcnt_channel_handle_t channel = NULL;
    pcnt_new_channel(counters[signal], &channel_config, &channel);
    pcnt_channel_set_edge_action(channel,
                                 count_rising ? PCNT_CHANNEL_EDGE_ACTION_INCREASE
                                              : PCNT_CHANNEL_EDGE_ACTION_HOLD,
                                 count_rising ? PCNT_CHANNEL_EDGE_ACTION_HOLD
                                              : PCNT_CHANNEL_EDGE_ACTION_INCREASE);
    pcnt_unit_add_watch_point(counters[signal], COUNTER_LIMIT);
    pcnt_unit_enable(counters[signal]);
    pcnt_unit_clear_count(counters[signal]);
    pcnt_unit_start(counters[signal]);
    return true;
}

void signal_monitor_clear_counts(void) {
    for (int signal = 0; signal < SIGNAL_COUNT; signal++) {
        if (counters[signal]) pcnt_unit_clear_count(counters[signal]);
    }
}

void signal_monitor_read_counts(edge_counts_t* counts_out) {
    memset(counts_out, 0, sizeof(*counts_out));
    for (int signal = 0; signal < SIGNAL_COUNT; signal++) {
        if (!counters[signal]) continue;
        pcnt_unit_get_count(counters[signal], &counts_out->edges[signal]);
        counts_out->counted[signal] = true;
    }
}

/* ---- edge time stamps ---- */

static bool IRAM_ATTR latch_edge_captured(mcpwm_cap_channel_handle_t channel,
                                          const mcpwm_capture_event_data_t* event, void* context) {
    (void)channel;
    (void)context;
    int index = latch_time_count;
    if (capturing && index < MAX_CAPTURED_LINES) {
        latch_times[index] = event->cap_value;
        latch_time_count = index + 1;
    }
    return false;
}

/* One channel per CKV edge: on the S31 a channel set to both edges only
 * reported rising ones. `context` is non-NULL for the rising-edge channel. */
static bool IRAM_ATTR gate_edge_captured(mcpwm_cap_channel_handle_t channel,
                                         const mcpwm_capture_event_data_t* event, void* context) {
    (void)channel;
    int index = gate_edge_count;
    if (capturing && index < MAX_CAPTURED_GATE_EDGES) {
        gate_edges[index].time = event->cap_value;
        gate_edges[index].rising = context != NULL;
        gate_edge_count = index + 1;
    }
    return false;
}

static bool create_capture_channel(int gpio_number, bool rising_edges,
                                   mcpwm_capture_event_cb_t callback, void* context,
                                   mcpwm_cap_channel_handle_t* channel_out) {
    mcpwm_capture_channel_config_t channel_config = {
        .gpio_num = gpio_number,
        .prescale = 1,
        .flags.pos_edge = rising_edges,
        .flags.neg_edge = !rising_edges,
    };
    if (mcpwm_new_capture_channel(capture_timer, &channel_config, channel_out) != ESP_OK) return false;
    mcpwm_capture_event_callbacks_t callbacks = {.on_cap = callback};
    mcpwm_capture_channel_register_event_callbacks(*channel_out, &callbacks, context);
    return true;
}

static bool create_capture(const squid_scan_pins_t* pins) {
    mcpwm_capture_timer_config_t timer_config = {
        .group_id = CAPTURE_GROUP,
        .clk_src = MCPWM_CAPTURE_CLK_SRC_DEFAULT,
        .resolution_hz = CAPTURE_RESOLUTION_HZ,
    };
    if (mcpwm_new_capture_timer(&timer_config, &capture_timer) != ESP_OK) return false;
    mcpwm_capture_timer_get_resolution(capture_timer, &capture_resolution_hz);
    static int rising_marker;
    if (!create_capture_channel(pins->latch_enable_gpio, true, latch_edge_captured, NULL,
                                &latch_capture) ||
        !create_capture_channel(pins->gate_clock_gpio, true, gate_edge_captured, &rising_marker,
                                &gate_rise_capture) ||
        !create_capture_channel(pins->gate_clock_gpio, false, gate_edge_captured, NULL,
                                &gate_fall_capture)) {
        return false;
    }
    mcpwm_capture_timer_enable(capture_timer);
    mcpwm_capture_timer_start(capture_timer);
    return true;
}

void signal_monitor_capture_begin(void) {
    latch_time_count = 0;
    gate_edge_count = 0;
    mcpwm_capture_channel_enable(latch_capture);
    mcpwm_capture_channel_enable(gate_rise_capture);
    mcpwm_capture_channel_enable(gate_fall_capture);
    capturing = true;
}

static uint32_t ticks_to_ns(uint32_t ticks) {
    return (uint32_t)((uint64_t)ticks * 1000000000u / capture_resolution_hz);
}

static void keep_range(uint32_t value, uint32_t* minimum, uint32_t* maximum) {
    if (value < *minimum) *minimum = value;
    if (value > *maximum) *maximum = value;
}

void signal_monitor_capture_end(gate_timing_report_t* report) {
    capturing = false;
    mcpwm_capture_channel_disable(latch_capture);
    mcpwm_capture_channel_disable(gate_rise_capture);
    mcpwm_capture_channel_disable(gate_fall_capture);

    memset(report, 0, sizeof(*report));
    report->capture_resolution_hz = capture_resolution_hz;
    report->line_period_min_ns = report->gate_rise_after_latch_min_ns =
        report->gate_fall_before_latch_min_ns = UINT32_MAX;

    /* For each line (from one XLE to the next): its length, and the CKV
     * edges inside it. Time stamps are unsigned and wrap; differences are
     * taken in unsigned arithmetic, which handles one wrap. */
    int gate_index = 0;
    for (int line = 0; line + 1 < latch_time_count; line++) {
        uint32_t line_start = latch_times[line];
        uint32_t line_length = latch_times[line + 1] - line_start;
        int rises = 0;
        int falls = 0;
        uint32_t rise_offset = 0;
        uint32_t fall_lead = 0;
        while (gate_index < gate_edge_count &&
               gate_edges[gate_index].time - line_start > line_length) {
            gate_index++; /* an edge before this line started */
        }
        while (gate_index < gate_edge_count && gate_edges[gate_index].time - line_start < line_length) {
            uint32_t offset = gate_edges[gate_index].time - line_start;
            if (gate_edges[gate_index].rising) {
                rises++;
                rise_offset = offset;
            } else {
                falls++;
                fall_lead = line_length - offset;
            }
            gate_index++;
        }
        report->lines_measured++;
        keep_range(ticks_to_ns(line_length), &report->line_period_min_ns, &report->line_period_max_ns);
        if (rises == 1 && falls == 1) {
            report->lines_with_one_gate_pulse++;
            keep_range(ticks_to_ns(rise_offset), &report->gate_rise_after_latch_min_ns,
                       &report->gate_rise_after_latch_max_ns);
            keep_range(ticks_to_ns(fall_lead), &report->gate_fall_before_latch_min_ns,
                       &report->gate_fall_before_latch_max_ns);
        }
    }
}

bool signal_monitor_create(const squid_scan_pins_t* pins) {
    bool all_counters = true;
    all_counters &= create_counter(SIGNAL_PIXEL_CLOCK, pins->pixel_clock_gpio, true);
    all_counters &= create_counter(SIGNAL_LATCH_ENABLE, pins->latch_enable_gpio, true);
    all_counters &= create_counter(SIGNAL_START_LINE, pins->start_line_gpio, false);
    all_counters &= create_counter(SIGNAL_GATE_START, pins->gate_start_gpio, false);
    all_counters &= create_counter(SIGNAL_GATE_CLOCK, pins->gate_clock_gpio, true);
    if (!all_counters) printf("monitor: not every signal got a pulse counter\n");
    bool capture_ready = create_capture(pins);
    if (!capture_ready) printf("monitor: capture timer unavailable\n");
    return capture_ready;
}

/* ---- edge timeline: three signals on one capture timer ---- */

#define TIMELINE_CAPTURE_GROUP 2
#define TIMELINE_CHANNELS 3
#define TIMELINE_EVENTS_PER_CHANNEL 24

typedef struct {
    uint32_t times[TIMELINE_EVENTS_PER_CHANNEL];
    volatile int count;
} timeline_channel_t;

static timeline_channel_t timeline_channels[TIMELINE_CHANNELS];
static volatile bool timeline_capturing;

static bool IRAM_ATTR timeline_edge_captured(mcpwm_cap_channel_handle_t channel,
                                             const mcpwm_capture_event_data_t* event, void* context) {
    (void)channel;
    timeline_channel_t* timeline = context;
    int index = timeline->count;
    if (timeline_capturing && index < TIMELINE_EVENTS_PER_CHANNEL) {
        timeline->times[index] = event->cap_value;
        timeline->count = index + 1;
    }
    return false;
}

void signal_monitor_print_timeline(const timeline_signal_t signals[3], void (*run)(void)) {
    static mcpwm_cap_timer_handle_t timer;
    mcpwm_cap_channel_handle_t channels[TIMELINE_CHANNELS] = {0};
    if (!timer) {
        mcpwm_capture_timer_config_t timer_config = {
            .group_id = TIMELINE_CAPTURE_GROUP,
            .clk_src = MCPWM_CAPTURE_CLK_SRC_DEFAULT,
            .resolution_hz = CAPTURE_RESOLUTION_HZ,
        };
        if (mcpwm_new_capture_timer(&timer_config, &timer) != ESP_OK) {
            printf("timeline: no capture timer\n");
            return;
        }
        mcpwm_capture_timer_enable(timer);
        mcpwm_capture_timer_start(timer);
    }
    for (int index = 0; index < TIMELINE_CHANNELS; index++) {
        timeline_channels[index].count = 0;
        mcpwm_capture_channel_config_t config = {
            .gpio_num = signals[index].gpio,
            .prescale = 1,
            .flags.pos_edge = signals[index].rising,
            .flags.neg_edge = !signals[index].rising,
        };
        if (mcpwm_new_capture_channel(timer, &config, &channels[index]) != ESP_OK) {
            printf("timeline: no capture channel\n");
            return;
        }
        mcpwm_capture_event_callbacks_t callbacks = {.on_cap = timeline_edge_captured};
        mcpwm_capture_channel_register_event_callbacks(channels[index], &callbacks,
                                                       &timeline_channels[index]);
        mcpwm_capture_channel_enable(channels[index]);
    }
    timeline_capturing = true;
    run();
    timeline_capturing = false;
    for (int index = 0; index < TIMELINE_CHANNELS; index++) {
        mcpwm_capture_channel_disable(channels[index]);
        mcpwm_del_capture_channel(channels[index]);
    }

    /* Merge the three lists in time order, relative to the earliest edge. */
    int next[TIMELINE_CHANNELS] = {0};
    bool have_origin = false;
    uint32_t origin = 0;
    for (int index = 0; index < TIMELINE_CHANNELS; index++) {
        if (timeline_channels[index].count == 0) continue;
        uint32_t first = timeline_channels[index].times[0];
        if (!have_origin || (int32_t)(first - origin) < 0) origin = first;
        have_origin = true;
    }
    printf("  timeline, ns from the first edge seen (first %d edges of each):\n",
           TIMELINE_EVENTS_PER_CHANNEL);
    for (;;) {
        int earliest = -1;
        for (int index = 0; index < TIMELINE_CHANNELS; index++) {
            if (next[index] >= timeline_channels[index].count) continue;
            if (earliest < 0 || (int32_t)(timeline_channels[index].times[next[index]] -
                                          timeline_channels[earliest].times[next[earliest]]) < 0) {
                earliest = index;
            }
        }
        if (earliest < 0) break;
        uint32_t time = timeline_channels[earliest].times[next[earliest]++];
        printf("    %9u  %s %s\n", (unsigned)ticks_to_ns(time - origin), signals[earliest].name,
               signals[earliest].rising ? "rises" : "falls");
    }
}
