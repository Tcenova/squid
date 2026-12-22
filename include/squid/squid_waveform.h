/** @file
 * squid: read access to waveform tables.
 *
 * A waveform says, for every frame ("phase") of an update, which way to push a
 * pixel that is going from one gray level to another. squid reads tables in
 * the epdiy data format:
 *
 *   waveform -> modes (DU, GC16, ...) -> temperature ranges -> phase table
 *
 * A phase table holds `phase_count` phases. Each phase is 64 bytes covering
 * 16 target levels x 16 current levels, two bits per entry:
 *   byte  = phase_bytes[target_level * 4 + current_level / 4]
 *   shift = 6 - 2 * (current_level % 4)
 *   code  = (byte >> shift) & 3          (an SQUID_DRIVE_* value)
 *
 * The struct definitions live in the waveform shim header
 * (third_party/epdiy_waveforms/include/boards/common/display/epdiy/epd_internals.h); this API only
 * handles them through pointers, so callers need not include it.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "squid_types.h"

#ifdef __cplusplus
extern "C" {
#endif

struct EpdWaveform;
struct EpdWaveformPhases;
typedef struct EpdWaveform squid_waveform_t;               /**< a whole waveform file */
typedef struct EpdWaveformPhases squid_waveform_phases_t;  /**< one mode at one temperature */

/** Mode numbers, as stored in the tables' `type` field (epdiy numbering). */
enum {
    SQUID_MODE_INIT = 0x0,
    SQUID_MODE_DU = 0x1,         /**< direct update: fast, black/white only */
    SQUID_MODE_GC16 = 0x2,       /**< 16-level gray, clears ghosting (flashes) */
    SQUID_MODE_GC16_FAST = 0x3,
    SQUID_MODE_A2 = 0x4,
    SQUID_MODE_GL16 = 0x5,       /**< 16-level gray, no flash, for text on white */
    SQUID_MODE_GL16_FAST = 0x6,
    SQUID_MODE_DU4 = 0x7,
    SQUID_MODE_GL4 = 0xA,
    SQUID_MODE_GL16_INV = 0xB,
};

/**
 * Transition index: one byte naming a pixel's (target level, current level)
 * pair. It is the index into a phase lookup table (see squid_pixels.h).
 */
static inline uint8_t squid_transition_index(uint8_t target_level, uint8_t current_level) {
    return (uint8_t)(((target_level & 0x0F) << 4) | (current_level & 0x0F));
}
static inline uint8_t squid_transition_target(uint8_t transition_index) {
    return (uint8_t)(transition_index >> 4);
}
static inline uint8_t squid_transition_current(uint8_t transition_index) {
    return (uint8_t)(transition_index & 0x0F);
}

/**
 * A set of transitions (256 possible), one bit each. The engine collects the
 * transitions present in an update so the planner can ignore table entries no
 * pixel uses.
 */
typedef struct {
    uint32_t bits[8]; /**< bit (index & 31) of word (index >> 5) */
} squid_transition_set_t;

static inline void squid_transition_set_clear(squid_transition_set_t* set) {
    for (int word_index = 0; word_index < 8; word_index++) set->bits[word_index] = 0;
}
static inline void squid_transition_set_fill_all(squid_transition_set_t* set) {
    for (int word_index = 0; word_index < 8; word_index++) set->bits[word_index] = 0xFFFFFFFFu;
}
static inline void squid_transition_set_add(squid_transition_set_t* set, uint8_t transition_index) {
    set->bits[transition_index >> 5] |= 1u << (transition_index & 31);
}
static inline bool squid_transition_set_contains(const squid_transition_set_t* set,
                                               uint8_t transition_index) {
    return ((set->bits[transition_index >> 5] >> (transition_index & 31)) & 1u) != 0;
}

/**
 * The phase table for `mode` at `temperature_celsius`, or NULL if the waveform
 * has no such mode. The temperature range containing the temperature is used;
 * outside every range, the nearest range is used.
 */
const squid_waveform_phases_t* squid_waveform_find_phases(const squid_waveform_t* waveform, int mode,
                                                      int temperature_celsius);

/** Number of phases (frames) in a phase table; 0 for NULL. */
int squid_waveform_phase_count(const squid_waveform_phases_t* phases);

/** The table's per-phase on-time value, or -1 when the table has none (frames
 * are then all the same length). The engine refuses tables that have them. */
int squid_waveform_phase_time(const squid_waveform_phases_t* phases, int phase_index);

/** The SQUID_DRIVE_* code for one transition in one phase. */
uint8_t squid_waveform_drive_code(const squid_waveform_phases_t* phases, int phase_index,
                                uint8_t current_level, uint8_t target_level);

/**
 * True when two phases drive every transition in `transitions` the same way
 * and have the same on-time, so one rendered frame can stand for both.
 * `transitions` NULL means all 256 transitions.
 */
bool squid_waveform_phases_drive_alike(const squid_waveform_phases_t* phases, int first_phase,
                                     int second_phase, const squid_transition_set_t* transitions);

/** True when a phase holds every transition in `transitions` (NULL = all 256). */
bool squid_waveform_phase_is_idle(const squid_waveform_phases_t* phases, int phase_index,
                                const squid_transition_set_t* transitions);

#ifdef __cplusplus
}
#endif
