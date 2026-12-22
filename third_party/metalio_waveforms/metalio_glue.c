/*
 * squid (MIT): glue between squid and the vendored Metalio waveform files.
 */
#include "squid_metalio_tables.h"

#include "boards/common/display/epdiy/epd_internals.h"
#include "src/my_waveform.h"

void squid_metalio_waveforms_init(void) { my_waveform_init(); }
const squid_waveform_t* squid_waveform_metalio(void) { return &MY_WAVEFORM; }
const squid_waveform_t* squid_waveform_metalio_fast(void) { return my_waveform_fast(); }
const squid_waveform_t* squid_waveform_metalio_short_du(void) { return my_waveform_short_du(); }
const squid_waveform_t* squid_waveform_metalio_gray8(void) { return my_waveform_gray8(); }
