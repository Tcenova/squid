/** @file
 * squid: epdiy's waveform tables, through squid types.
 *
 * The tables are vendored, unmodified, under third_party/epdiy_waveforms and
 * are LGPL-3.0 (see PROVENANCE.md there); this header is squid's own.
 *
 * SPDX-License-Identifier: MIT
 */
#pragma once

#include "squid_waveform.h"

#ifdef __cplusplus
extern "C" {
#endif

/** epdiy's ED047TC1 table, as in epdiy. squid_engine_update refuses all of it
 * (SQUID_ERR_ARG): every mode has per-phase times (0.8 to 100 us per row), and
 * its pushes depend on them. For inspection only until the scan supports them. */
const squid_waveform_t* squid_waveform_epdiy_ED047TC1(void);
/** epdiy's ED047TC2 table as Metalio modified it: one more DU phase at the
 * highest temperature range, per-phase times on one GC16 and one GL16 range (PROVENANCE.md).
 *
 * Its tables cover 15 to 38 °C. The vendored file pairs them with the wrong
 * temperatures; squid corrects that.
 *
 * squid_engine_update refuses GL16 at 24-26 °C and GC16 from 33 °C up
 * (SQUID_ERR_ARG): those are the two tables Metalio added per-phase times to.
 * The comments there say the change is meant, but not what it was tested on,
 * and Metalio's own display code does not apply the times, so squid neither
 * guesses nor drops them. */
const squid_waveform_t* squid_waveform_epdiy_ED047TC2(void);

#ifdef __cplusplus
}
#endif
