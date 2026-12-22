/*
 * epdiy's waveform data types, from epdiy's src/epd_internals.h
 * (https://github.com/vroland/epdiy, LGPL-3.0; see ../../../../../LICENSE.epdiy
 * and ../../../../../PROVENANCE.md).
 *
 * The vendored waveform files (epdiy's and Metalio's) include this path
 * verbatim. This header keeps only the waveform data types they use, with
 * epdiy's member order and types so the tables keep their binary layout, plus
 * the extern declarations for the epdiy_* tables. It holds no code.
 *
 * The structs are given tags (the originals are anonymous) so squid's public
 * headers can forward-declare them; tags do not change layout.
 */
#ifndef EPD_INTERNALS_H
#define EPD_INTERNALS_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct EpdWaveformPhases {
    int phases;
    const uint8_t* luts;     /* [phases][16 (to)][4] bytes, 2 bits per "from" level */
    const int* phase_times;  /* per-phase on-time, or NULL for uniform frames */
} EpdWaveformPhases;

typedef struct EpdWaveformMode {
    uint8_t type;
    uint8_t temp_ranges;
    struct EpdWaveformPhases const** range_data;
} EpdWaveformMode;

typedef struct EpdWaveformTempInterval {
    int min;
    int max;
} EpdWaveformTempInterval;

typedef struct EpdWaveform {
    uint8_t num_modes;
    uint8_t num_temp_ranges;
    struct EpdWaveformMode const** mode_data;
    struct EpdWaveformTempInterval const* temp_intervals;
} EpdWaveform;

extern const EpdWaveform epdiy_ED060SC4;
extern const EpdWaveform epdiy_ED097OC4;
extern const EpdWaveform epdiy_ED047TC1;
extern const EpdWaveform epdiy_ED047TC2;
extern const EpdWaveform epdiy_ED097TC2;
extern const EpdWaveform epdiy_ED060XC3;
extern const EpdWaveform epdiy_ED060SCT;
extern const EpdWaveform epdiy_ED133UT2;
extern const EpdWaveform epdiy_NULL;

#ifdef __cplusplus
}
#endif

#endif /* EPD_INTERNALS_H */
