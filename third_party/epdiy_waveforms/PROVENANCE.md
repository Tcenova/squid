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
| `epdiy_ED047TC2.h` | **no upstream version matches: Metalio modified it.** Changes against `c4be794`: DU at the highest temperature range (`epd_wp_ED047TC2_1_11_data`) has 16 phases instead of 15; per-phase drive times added to GC16 `epd_wp_ED047TC2_2_11` and GL16 `epd_wp_ED047TC2_5_8` (the latter's array is named `epd_wp_ED047TC2_2_8_times`; with Chinese comments: "front short pulses, add a bit", "middle is the main drive, double the force"). All other tables in the file are identical. |

## License

epdiy is **LGPL-3.0** (upstream `LICENSE`, copied here as `LICENSE.epdiy`). The LGPL-3.0 adds
permissions to the GPL-3.0, whose text is next to it (`COPYING.GPL-3.0`); a program that contains
these tables has to come with both (LGPL-3.0 section 4b). These tables are
epdiy-generated data and are LGPL-3.0, Metalio's modified `epdiy_ED047TC2.h` included: a
modified LGPL file stays LGPL. The Metalio repository's own license note says the same, and that
its root MIT license does not re-license epdiy-derived code.

These tables are the only LGPL-3.0 data in squid; `../epdiy_types` holds epdiy's declarations of
the data types. squid's own code is MIT and does not need these tables: the host tests and tools use them for comparison, and the Metalio E-Ink4-Plus
uses Metalio's tables (`../metalio_waveforms`, MIT).

The tables are compiled by, and reached through, squid's own `src/waveforms/epdiy_tables.c` and
`include/squid/squid_epdiy_waveforms.h` (MIT).
