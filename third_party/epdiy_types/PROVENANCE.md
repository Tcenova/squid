# epdiy's waveform data types: provenance

`include/boards/common/display/epdiy/epd_internals.h` holds epdiy's declarations of the waveform
data types (`EpdWaveformPhases`, `EpdWaveformMode`, `EpdWaveformTempInterval`, `EpdWaveform`) and
the names of its tables, from `src/epd_internals.h` of the epdiy project
(https://github.com/vroland/epdiy, LGPL-3.0, `LICENSE.epdiy`; the GPL-3.0 it builds on is
`../epdiy_waveforms/COPYING.GPL-3.0`).

It is **not** a verbatim copy. squid's version keeps only those declarations and gives the structs
tags so squid's headers can forward-declare them; the memory layout is unchanged. The long include
path is the one the vendored waveform files (`../epdiy_waveforms`, `../metalio_waveforms`) use, so
that those files can stay unmodified.

The header holds no code: only data structure layouts, which LGPL-3.0 section 3 lets object code
use under any terms, with a notice. squid's core reads waveform tables through these types.
