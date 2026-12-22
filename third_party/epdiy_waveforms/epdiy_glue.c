/*
 * squid (MIT): glue between squid and the vendored epdiy tables.
 */
#include "squid_epdiy_tables.h"

#include "boards/common/display/epdiy/epd_internals.h"

const squid_waveform_t* squid_waveform_epdiy_ED047TC1(void) { return &epdiy_ED047TC1; }
const squid_waveform_t* squid_waveform_epdiy_ED047TC2(void) { return &epdiy_ED047TC2; }
