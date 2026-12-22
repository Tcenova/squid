# Vendored epdiy waveform tables: provenance

**Everything in `src/` is a byte-for-byte copy.** Do not edit those files; put any adaptation in
squid's own code. `sha256sums.txt` lets anyone check that the copy is unmodified.

These are epdiy's generated waveform tables (`epdiy_*.h`), from the epdiy project
(https://github.com/vroland/epdiy, LGPL-3.0). squid took the bytes from the copy inside the
Metalio E-Ink4-Plus firmware, the same commit as `../metalio_waveforms` (`8c3359f`, path
`main/boards/common/display/epdiy/waveforms/`).

Checked against every version in upstream vroland/epdiy's history (clone at `42c1612`,
2026-08-23):

| File | Upstream match |
|---|---|
| `epdiy_ED047TC1.h`, `ED060SC4`, `ED060SCT`, `ED060XC3`, `ED097OC4`, `ED097TC2`, `ED133UT2` | byte-identical to `src/waveforms/` at `c4be794` (2023-08-31, the last change to these files) |
| `epdiy_NULL.h` | byte-identical to `src/waveforms/epdiy_NULL.h` at `0f82037` |
| `epdiy_ED047TC2.h` | **no upstream version matches: Metalio modified it.** Changes against `c4be794`: DU at the highest temperature range (`epd_wp_ED047TC2_1_11_data`) has 16 phases instead of 15; per-phase drive times added for GC16 `epd_wp_ED047TC2_2_8` and `_2_11` (`*_times`, with Chinese comments: "front short pulses, add a bit", "middle is the main drive, double the force"). All other tables in the file are identical. |

## License

epdiy is **LGPL-3.0** (upstream `LICENSE`, copied here as `LICENSE.epdiy`). These tables are
epdiy-generated data and are LGPL-3.0, Metalio's modified `epdiy_ED047TC2.h` included: a
modified LGPL file stays LGPL. The Metalio repository's own license note says the same, and that
its root MIT license does not re-license epdiy-derived code.

This directory is the only LGPL-3.0 part of squid. squid's own code is MIT and does not need
these tables: the host tests and tools use them for comparison, and the Metalio E-Ink4-Plus
uses Metalio's tables (`../metalio_waveforms`, MIT).

## From epdiy (LGPL-3.0)

- `include/boards/common/display/epdiy/epd_internals.h`: epdiy's declarations of the waveform
  data types (`EpdWaveformPhases`, `EpdWaveformMode`, `EpdWaveformTempInterval`, `EpdWaveform`)
  and the names of its tables, as in upstream `src/epd_internals.h`, at the include path the
  vendored files (epdiy's and Metalio's) expect. squid's version keeps only those declarations
  and gives the structs tags so squid's headers can forward-declare them (layout unchanged).
  It holds no code: only data structure layouts, which LGPL-3.0 section 3 lets object code use
  under any terms, with a notice.

## squid's own files in this directory (MIT)

- `builtin_tables.c`: instantiates the `epdiy_*.h` tables once.
- `epdiy_glue.c`, `include/squid_epdiy_tables.h`: expose the tables through squid types.
