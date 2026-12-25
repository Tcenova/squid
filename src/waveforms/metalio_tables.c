/*
 * SQUID: access to the vendored Metalio waveform files, which are compiled
 * unmodified from third_party/metalio_waveforms/src (see PROVENANCE.md there).
 *
 * SPDX-License-Identifier: MIT
 */
#include "squid/squid_metalio_waveforms.h"

#include "boards/common/display/epdiy/epd_internals.h"

#include "../../third_party/metalio_waveforms/src/my_waveform.h"

void squid_metalio_waveforms_init(void) { my_waveform_init(); }
const squid_waveform_t* squid_waveform_metalio(void) { return &MY_WAVEFORM; }
const squid_waveform_t* squid_waveform_metalio_fast(void) { return my_waveform_fast(); }
const squid_waveform_t* squid_waveform_metalio_short_du(void) { return my_waveform_short_du(); }
const squid_waveform_t* squid_waveform_metalio_gray8(void) { return my_waveform_gray8(); }
