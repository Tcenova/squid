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
const squid_waveform_t* squid_waveform_epdiy_ED047TC2(void) { return &epdiy_ED047TC2; }
