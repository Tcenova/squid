/** @file
 * SQUID: epdiy's waveform tables, through SQUID types.
 *
 * The tables are vendored, unmodified, under third_party/epdiy_waveforms and
 * are LGPL-3.0 (see PROVENANCE.md there); this header is SQUID's own. Device
 * builds do not include them: add src/waveforms/epdiy_tables.c to yours.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "squid_waveform.h"

#ifdef __cplusplus
extern "C" {
#endif

/** The ED047TC1 table. For inspection only: every mode has per-phase times, so
 * squid_engine_update refuses it (SQUID_ERR_ARG). */
const squid_waveform_t* squid_waveform_epdiy_ED047TC1(void);
/** The ED047TC2 table, for 15 to 38 °C. It differs from epdiy's original (see
 * PROVENANCE.md). GL16 at 24-26 °C and GC16 from 33 °C up have per-phase times,
 * so squid_engine_update refuses them (SQUID_ERR_ARG). */
const squid_waveform_t* squid_waveform_epdiy_ED047TC2(void);

#ifdef __cplusplus
}
#endif
