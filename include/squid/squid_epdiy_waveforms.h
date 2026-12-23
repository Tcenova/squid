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

/** epdiy's ED047TC1 table, as in epdiy. */
const squid_waveform_t* squid_waveform_epdiy_ED047TC1(void);
/** epdiy's ED047TC2 table as Metalio modified it: one more DU phase at the
 * highest temperature range, per-phase times on two GC16 ranges (PROVENANCE.md).
 *
 * Its tables cover 15 to 38 °C. The vendored file pairs them with the wrong
 * temperatures; squid corrects that. The engine refuses GC16 at 24-26 °C and
 * from 33 °C up (SQUID_ERR_ARG): those two tables have per-phase times (see
 * squid_engine_update). */
const squid_waveform_t* squid_waveform_epdiy_ED047TC2(void);

#ifdef __cplusplus
}
#endif
