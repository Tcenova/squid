/*
 * squid: access to the vendored epdiy waveform tables.
 *
 * The epdiy_*.h files define (not declare) their tables, so each must be
 * compiled exactly once: here. This file is squid's own code (MIT); the tables
 * it includes are LGPL-3.0, see third_party/epdiy_waveforms/PROVENANCE.md.
 *
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_epdiy_waveforms.h"

#include "boards/common/display/epdiy/epd_internals.h"

#include "../../third_party/epdiy_waveforms/src/epdiy_ED047TC1.h"
#include "../../third_party/epdiy_waveforms/src/epdiy_ED047TC2.h"
#include "../../third_party/epdiy_waveforms/src/epdiy_ED060SC4.h"
#include "../../third_party/epdiy_waveforms/src/epdiy_ED060SCT.h"
#include "../../third_party/epdiy_waveforms/src/epdiy_ED060XC3.h"
#include "../../third_party/epdiy_waveforms/src/epdiy_ED097OC4.h"
#include "../../third_party/epdiy_waveforms/src/epdiy_ED097TC2.h"
#include "../../third_party/epdiy_waveforms/src/epdiy_ED133UT2.h"
#include "../../third_party/epdiy_waveforms/src/epdiy_NULL.h"

const squid_waveform_t* squid_waveform_epdiy_ED047TC1(void) { return &epdiy_ED047TC1; }

/*
 * The file holds tables 5 to 11 of a 14-range set (their names end in the
 * number), but lists the intervals of all 14 from range 0. Its own top struct
 * therefore pairs table 5, made for 15-18 °C, with 0-3 °C, and takes table 11
 * (33-38 °C) for everything from 18 °C up. This one starts the intervals at
 * range 5, so every table gets its own.
 */
#define ED047TC2_FIRST_RANGE 5
#define ED047TC2_RANGE_COUNT 7
static const EpdWaveform ED047TC2_with_matching_ranges = {
    .num_modes = sizeof(ed047tc2_modes) / sizeof(ed047tc2_modes[0]),
    .num_temp_ranges = ED047TC2_RANGE_COUNT,
    .mode_data = &ed047tc2_modes[0],
    .temp_intervals = &ed047tc2_intervals[ED047TC2_FIRST_RANGE],
};

const squid_waveform_t* squid_waveform_epdiy_ED047TC2(void) { return &ED047TC2_with_matching_ranges; }
