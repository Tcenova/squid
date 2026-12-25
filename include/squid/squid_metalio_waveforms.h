/** @file
 * SQUID: Metalio's own waveform tables (the my_waveform* files), through SQUID
 * types. epdiy's tables are in squid_epdiy_waveforms.h.
 *
 * The tables are vendored, unmodified, under third_party/metalio_waveforms:
 * MIT, with mindreset's eight-gray tables under Apache-2.0 (see PROVENANCE.md
 * there). This header is SQUID's own.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "squid_waveform.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Builds the tables that are generated at run time; safe to call more than once. */
void squid_metalio_waveforms_init(void);

/** MY_WAVEFORM: DU, GC16 and GL16 for squid_panel_ED047TC2_1216. Call
 * squid_metalio_waveforms_init() first.
 *
 * Experimental, not the panel maker's waveform: its long-term effect on the
 * panel is not confirmed. */
const squid_waveform_t* squid_waveform_metalio(void);
/** The trimmed (shorter) set, cut from MY_WAVEFORM by code; NULL if init could not allocate it. */
const squid_waveform_t* squid_waveform_metalio_fast(void);
/** The short DU table (7-8 frames). */
const squid_waveform_t* squid_waveform_metalio_short_du(void);
/** The eight-gray table (Apache-2.0). */
const squid_waveform_t* squid_waveform_metalio_gray8(void);

#ifdef __cplusplus
}
#endif
