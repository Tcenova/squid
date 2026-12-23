/** @file
 * squid: Metalio's own waveform tables (the my_waveform* files), through squid
 * types. epdiy's tables are in squid_epdiy_waveforms.h.
 *
 * The tables are vendored, unmodified, under third_party/metalio_waveforms:
 * MIT, with mindreset's eight-gray tables under Apache-2.0 (see PROVENANCE.md
 * there). This header is squid's own.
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

/** MY_WAVEFORM: DU, GC16 and GL16, the default set Metalio's firmware uses for
 * the Metalio E-Ink4-Plus glass (E0470A14_AF). Call squid_metalio_waveforms_init()
 * first: part of it is generated at run time.
 *
 * Not the panel maker's waveform: Metalio's display list (displays.c) calls it
 * "an experimental table until the factory LUT is supplied". It works on the
 * tested device; its long-term effect on the panel is not confirmed. */
const squid_waveform_t* squid_waveform_metalio(void);
/** The trimmed (shorter) set, cut from MY_WAVEFORM by code; NULL if init could not allocate it. */
const squid_waveform_t* squid_waveform_metalio_fast(void);
/** The short DU table: hand-written in code (7-8 frames), not studio data. */
const squid_waveform_t* squid_waveform_metalio_short_du(void);
/** The eight-gray table (my_gray8_*: mindreset, Apache-2.0, shipped by Metalio). */
const squid_waveform_t* squid_waveform_metalio_gray8(void);

#ifdef __cplusplus
}
#endif
