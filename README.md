# SQUID

**S**can-**Q**ueued **U**ltra-fast **I**nk **D**river.

Raw-parallel e-paper scan driver for the ESP32-S31 (ESP-IDF), designed to keep
the CPU out of the scan timing: frames are rendered ahead and scanned by
LCD_CAM + DMA, with the gate clock from MCPWM. Written for the ESP32-S3 too,
but untested there (see below).
C prefix: `squid_` (macros `SQUID_`).

**Status:** runs on the Metalio E-Ink4-Plus (ESP32-S31) as the display driver
of a CrossPoint Reader build: exact 85 Hz frames, 16 grey levels, VCOM
calibration.

## Supported hardware

| Chip | Status |
|---|---|
| ESP32-S31 | Tested on the Metalio E-Ink4-Plus (ED047TC2-class panel, TPS65185 power chip). |
| ESP32-S3 | **Untested.** The library compiles for it (checked with `examples/first_light`, ESP-IDF 6.1) but has never run on one, and there is no ESP32-S3 board file yet. `benchmarks/kernels` does not build for it (it calls an ESP32-S31-only DMA function). |

## Layout

| Path | What |
|---|---|
| `include/squid/` | public headers |
| `src/core/` | portable core: waveform access, row kernels, frame planner, update engine, timing model, panel presets |
| `src/sim/` | host-only simulator, PNG and VCD writers |
| `third_party/epdiy_waveforms/` | epdiy's waveform tables (as shipped in Metalio's firmware), copied verbatim; LGPL-3.0 (the only LGPL part; used by host tests and tools), see `PROVENANCE.md` |
| `third_party/metalio_waveforms/` | Metalio's own waveform additions (`my_waveform*`) and mindreset's gray8 tables, copied verbatim; MIT (Metalio) and Apache-2.0 (gray8), see `PROVENANCE.md` |
| `test/` | host unit tests (`ctest`) |
| `examples/host_sim/` | simulates GC16 and DU updates on the Metalio panel, writes PNGs and a VCD |
| `examples/first_light/` | ESP32-S31, Metalio E-Ink4-Plus: first panel-powered run: clear to white, an alignment pattern (or a VCOM calibration run) |
| `examples/scan_bringup/` | ESP32-S31, Metalio E-Ink4-Plus: scan backend checks with the panel power off |
| `benchmarks/host_render/` | render cost on the host (ratios between versions, not target numbers) |
| `benchmarks/kernels/` | on-target check and timing of the row kernels (ESP32-S31) |
| `tools/waveform_report.c` | prints what a waveform table does to each grey level |

## Build and test on a PC

```sh
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
./build/examples/host_sim/squid_host_sim out    # PNGs + frame_start.vcd in out/
./build/benchmarks/host_render/squid_bench_render
```

## Build an ESP32 example or benchmark

```sh
. ~/esp/esp-idf-v6.1/export.sh
idf.py -C examples/first_light set-target esp32s31 build flash monitor
```

## How an update works

1. Compare the target image with the believed glass state: dirty rows and the
   set of transitions (target level, current level) present.
2. Plan: merge consecutive waveform phases that drive the present transitions
   alike into runs, and drop idle phases at the edges. A run is rendered once
   and scanned `frame_count` times (on hardware, a DMA descriptor loop).
3. Render each run into packed 2-bit drive codes; rows with nothing to drive
   point at one shared all-hold row.
   With a row copier (`squid_engine_config_t.row_copier`, on ESP32 the GDMA
   copier in `squid_dma_copier.h`), bands of transition rows are copied from
   PSRAM into a small internal-RAM ring while the band before is rendered,
   so the render kernel never waits on PSRAM.

The planned path is tested to give a pixel-identical simulated result to
rendering every phase.

## Conventions

- 4-bit images: two pixels per byte, even pixel in the low nibble, 0 = black, 15 = white.
- Drive-code packing on the bus is a board setting (`squid_code_packing_t`).
- Code style: descriptive names, no single-letter identifiers, every file and
  public function documented.
