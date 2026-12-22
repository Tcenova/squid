/*
 * squid (MIT): access to the vendored epdiy waveform tables through squid types.
 * License of the tables themselves: LGPL-3.0 (epdiy), see ../PROVENANCE.md.
 */
#pragma once

#include "squid/squid_waveform.h"

#ifdef __cplusplus
extern "C" {
#endif

/* epdiy's ED047TC1 table, as in epdiy. */
const squid_waveform_t* squid_waveform_epdiy_ED047TC1(void);
/* epdiy's ED047TC2 table as Metalio modified it: one more DU phase at the
 * highest temperature range, per-phase times on two GC16 ranges (PROVENANCE.md). */
const squid_waveform_t* squid_waveform_epdiy_ED047TC2(void);

#ifdef __cplusplus
}
#endif
