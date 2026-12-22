# SQUID

**S**can-**Q**ueued **U**ltra-fast **I**nk **D**river.

Raw-parallel e-paper scan driver for the ESP32-S31 (ESP-IDF), designed to keep
the CPU out of the scan timing: frames are rendered ahead and scanned by
LCD_CAM + DMA, with the gate clock from MCPWM. The portable core also builds
for the ESP32-S3, but the scan backend does not exist there yet (see below).
C prefix: `squid_` (macros `SQUID_`).

**Status:** runs on the Metalio E-Ink4-Plus (ESP32-S31) as the display driver
of a CrossPoint Reader build: exact 85 Hz frames, 16 grey levels, VCOM
calibration.

## Supported hardware

| Chip | Status |
|---|---|
| ESP32-S31 | Tested on the Metalio E-Ink4-Plus (ED047TC2-class panel, TPS65185 power chip). |
| ESP32-S3 | **Not supported yet.** The library, `examples/first_light` and `benchmarks/kernels` compile for it (ESP-IDF 6.1), but the scan backend is ESP32-S31 only: on other targets it is a stub that returns `SQUID_ERR_ARG`. The vector kernels are S31 instructions too, so the S3 uses the plain C kernels. Nothing has run on an S3, and there is no S3 board file. |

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
| `tools/doc_data.c`, `tools/doc_figures.py` | generate the figures in `docs/figures/` from squid's own code |
| `docs/` | [how squid works](docs/architecture.md), [hardware accelerators](docs/hardware.md), [adding a board](docs/adding-a-board.md) |
| `.github/workflows/` | CI: host build with warnings as errors, unit tests, simulator run, vendored-file checksums, documentation figures up to date |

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

## Using squid

A minimal display layer on the Metalio E-Ink4-Plus, condensed from
`examples/first_light` (error handling left out for brevity). Every call
returns a `squid_err_t`; check them in real code.

**Setup, once:**

```c
#include "esp_heap_caps.h"
#include "squid/boards/squid_board_metalio_plus.h"
#include "squid/squid_engine.h"
#include "squid/squid_metalio_waveforms.h"
#include "squid/squid_scan.h"

static squid_board_ops_t power;
static squid_scan_t* scan;
static squid_engine_t* engine;

void display_setup(void) {
    /* Board: switches the power chip off at once and arms a power-on time limit.
     * VCOM is per panel: measure it (squid_metalio_plus_calibrate_vcom) and store it. */
    squid_metalio_plus_config_t board_config = {.vcom_millivolts = 2020};
    squid_metalio_plus_t* board;
    squid_metalio_plus_create(&board_config, &board);
    power = squid_metalio_plus_board_ops(board);

    /* Scan: LCD_CAM and DMA send the rows, MCPWM makes the gate clock. */
    const squid_panel_timing_t* panel = squid_metalio_plus_panel();
    squid_scan_config_t scan_config = {
        .panel = panel,
        .pins = squid_metalio_plus_scan_pins(),
        .rows_may_be_in_external_memory = true,
    };
    squid_scan_create(&scan_config, &scan);

    /* Engine, with its large buffers in PSRAM. */
    size_t pixels = (size_t)panel->width * panel->height;
    squid_engine_config_t engine_config = {
        .width = panel->width,
        .height = panel->height,
        .packing = SQUID_METALIO_PLUS_PACKING,
        .use_transition_buffer = true,
        .frame_buffer_count = 3, /* render ahead while a frame scans */
        .glass_state_buffer = heap_caps_aligned_alloc(16, pixels / 2, MALLOC_CAP_SPIRAM),
        .frame_buffer = heap_caps_aligned_alloc(16, 3 * pixels / 4, MALLOC_CAP_SPIRAM),
        .transition_buffer = heap_caps_aligned_alloc(16, pixels, MALLOC_CAP_SPIRAM),
    };
    squid_engine_create(&engine_config, &engine);
    squid_metalio_waveforms_init();

    /* What the glass shows at boot is unknown: assume black, so the first
     * update (with SQUID_UPDATE_DRIVE_ALL_PIXELS) drives every pixel. */
    squid_engine_fill_glass_state(engine, SQUID_LEVEL_BLACK);
}
```

**One update:** images are 4-bit, `width / 2 * height` bytes, 0 = black,
15 = white.

```c
squid_err_t display_show(const uint8_t* image, int mode, unsigned flags) {
    squid_err_t result = power.power_on(power.context); /* powers off again if it fails */
    if (result != SQUID_OK) return result;
    power.set_output_enable(power.context, true);

    squid_frame_sink_t sink = squid_scan_sink(scan);
    squid_update_request_t request = {
        .target_image = image,
        .waveform = squid_waveform_metalio(),
        .mode = mode,              /* SQUID_MODE_GC16 (16 greys) or SQUID_MODE_DU (fast, black and white) */
        .temperature_celsius = 25, /* measure it if the board can: it picks the table */
        .flags = flags,            /* 0: only changed pixels are driven */
    };
    squid_update_stats_t stats;
    result = squid_engine_update(engine, &request, &sink, &stats);
    /* A power fault during the update means the panel was driven wrongly. */
    if (result == SQUID_OK) result = power.check_power(power.context);

    power.set_output_enable(power.context, false);
    power.power_off(power.context);
    return result;
}
```

If an update fails, the panel may show neither the old image nor the new one
(`stats.frames_scanned` says whether anything reached it). Make the next
update a GC16 with `SQUID_UPDATE_DRIVE_ALL_PIXELS`.

A display layer that updates often can keep the panel powered between updates
(powering on takes about 85 ms on the Plus), as long as it powers off after a
short idle time and calls `check_power` before each update. A panel must never
stay powered without being scanned for long.

To support other hardware, see [docs/adding-a-board.md](docs/adding-a-board.md).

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
