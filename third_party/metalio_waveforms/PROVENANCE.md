# Vendored Metalio waveforms: provenance

**Everything in `src/` is a byte-for-byte copy.** Do not edit those files; put any adaptation in
squid's own code. `sha256sums.txt` lets anyone check that the copy is unmodified.

These are Metalio's own waveform files, kept in the epdiy folder of its firmware: the
`my_waveform*` files, plus the eight-gray tables it ships. They are not part of epdiy: no
version of upstream epdiy (https://github.com/vroland/epdiy) contains them. Free-Ink's epdiy
fork (branch `esp32s31`) carries copies taken from Metalio. epdiy's own tables (`epdiy_*.h`),
taken from the same Metalio commit, are in `../epdiy_waveforms`.

| | |
|---|---|
| Source | https://github.com/CloudZao/Metalio-E-INK4-Plus |
| Commit | `8c3359f45a3ce88080d84ea584dce69afa112ff4` (2026-12-19, "v2.0.94版本") |
| Path | `main/boards/common/display/epdiy/waveforms/` |
| Files | `my_waveform*` (7), `my_gray8_*` (2), `LICENSE.gray8`; the repository's root `LICENSE` is copied here as `LICENSE.metalio` |

What the files hold:

- `my_waveform_du.h`, `my_waveform_gc.h`, `my_waveform_gl.h`: tables produced with "EPD
  Waveform Engineering Studio V2" (`TB8_24_DU`, ...): DU 20 phases, GC16 and GL16 48 phases.
  The files do not say which panel data the studio generated them from.
- `my_waveform.c`, `my_waveform_trim.c`: Metalio code that builds more tables at run time:
  the trimmed ("fast") GC16/GL16 set cut from the studio tables, and hand-written tables such
  as the short DU (7-8 frames). The hand-written frame counts were chosen on Metalio's epdiy
  driver, whose frames are longer than squid's (measured 16-23 ms against 11.76 ms).
- `my_gray8_*.h`: **Apache-2.0, Copyright 2026 mindreset** (`src/LICENSE.gray8`).

## License

- `my_waveform*`: **MIT, Copyright (c) 2025 Shenzhen Xinzhi Future Technology Co., Ltd. and
  project contributors** (the Metalio repository's root license, `LICENSE.metalio`). The files
  carry no header of their own. They use epdiy's waveform data types (see `../epdiy_waveforms`),
  which does not make them part of epdiy. The Metalio repository's license note
  (`tools/firmware-pocket-skill/.../licenses/driver-origin.md`) treats *epdiy-derived* code as
  LGPL-3.0; these files are not epdiy-derived.
- `my_gray8_*.h`: **Apache-2.0, Copyright 2026 mindreset** (`src/LICENSE.gray8`).

## squid's own files in this directory (MIT)

- `host_stubs/`: `esp_log.h` / `esp_heap_caps.h` stand-ins for host builds.
- `metalio_glue.c`, `include/squid_metalio_tables.h`: expose the tables through squid types.

The vendored files include `boards/common/display/epdiy/epd_internals.h`, epdiy's declaration
of the waveform data types; it lives in `../epdiy_waveforms/include` with epdiy's other files
(LGPL-3.0, see there).
