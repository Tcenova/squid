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
| ESP32-S31 | Tested on the Metalio E-Ink4-Plus (1216 x 684 panel, called ED047TC2 or E0470A14-AF by the vendor; TPS65185 power chip). |
| ESP32-S3 | **Planned, not working yet.** The chip has what squid needs: LCD_CAM, MCPWM, DMA, and vector instructions that match the ones the S31 kernels use. Still missing: the scan backend (for now a stub that returns `SQUID_ERR_UNSUPPORTED`), a board file, and the S3 version of the vector kernels, so S3 builds use the plain C kernels. The library, `examples/first_light` and `benchmarks/kernels` compile for it (ESP-IDF 6.1.1); nothing has run on an S3. |

## Layout

| Path | What |
|---|---|
| `include/squid/` | public headers |
| `src/core/` | portable core: waveform access, row kernels, frame planner, update engine, timing model, panel presets; its headers (`kernels.h`, `plan.h`) are internal |
| `src/esp/` | ESP-IDF side: scan backend, power chip, DMA row copier, board files |
| `src/waveforms/` | access to the vendored waveform tables |
| `src/sim/` | host-only simulator, PNG and VCD writers |
| `third_party/epdiy_waveforms/` | epdiy's waveform tables (as shipped in Metalio's firmware), copied verbatim; LGPL-3.0 (used by host tests and tools), see `PROVENANCE.md` |
| `third_party/epdiy_types/` | epdiy's declarations of the waveform data types (no code); LGPL-3.0, see `PROVENANCE.md` |
| `third_party/metalio_waveforms/` | Metalio's own waveform additions (`my_waveform*`) and mindreset's gray8 tables, copied verbatim; MIT (Metalio) and Apache-2.0 (gray8), see `PROVENANCE.md` |
| `test/` | host unit tests (`ctest`) |
| `examples/host_sim/` | simulates GC16 and DU updates on the 1216 x 684 panel, writes PNGs and a VCD |
| `examples/first_light/` | ESP32-S31, Metalio E-Ink4-Plus: first panel-powered run: measure VCOM, clear to white, draw an alignment pattern |
| `examples/scan_bringup/` | ESP32-S31, Metalio E-Ink4-Plus: scan backend checks with the panel power off |
| `benchmarks/host_render/` | render cost on the host (ratios between versions, not target numbers) |
| `benchmarks/kernels/` | on-target check and timing of the row kernels (ESP32-S31) |
| `tools/waveform_report.c` | prints what a waveform table does to each grey level |
| `tools/doc_data.c`, `tools/doc_figures.py` | generate the figures in `docs/figures/` from squid's own code |
| `docs/` | [how squid works](docs/architecture.md), [hardware accelerators](docs/hardware.md), [adding a board](docs/adding-a-board.md) |
| `.github/workflows/` | CI: host build with warnings as errors, unit tests, simulator run, vendored-file checksums, documentation figures up to date; ESP-IDF builds of the examples and the kernel benchmark |
| `CHANGELOG.md` | what changed in each version |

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
. ~/esp/esp-idf/export.sh
idf.py -C examples/first_light set-target esp32s31 build flash monitor
```

## Add squid to a project

- **ESP-IDF:** squid is a component (`idf_component.yml`, `CMakeLists.txt` at
  the top level). Put the repository (for example as a git submodule) in your
  project's `components/` directory, or add its path to `EXTRA_COMPONENT_DIRS`
  as the examples do. Keep the directory name `squid`: ESP-IDF names a
  component after its directory.
- **PlatformIO:** `library.json` builds the core, the ESP backend and the
  vendored tables; add the repository as a library (`lib_deps` with a path or
  git URL).
- **Requirements:** ESP-IDF 6.1.1 or newer (6.1.1 is the version tested; 6.1
  has only preview support for the ESP32-S31 and does not build squid), PSRAM enabled
  (`CONFIG_SPIRAM=y`, `CONFIG_SPIRAM_USE_MALLOC=y`) for the image and frame
  buffers. The examples' `sdkconfig.defaults` show a working set.

## Using squid

A minimal display layer on the Metalio E-Ink4-Plus, condensed from
`examples/first_light` (error handling left out for brevity). Calls
that can fail return a `squid_err_t`; check them in real code.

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
     * VCOM is per panel: measure it (squid_tps65185_power_calibrate_vcom) and store it. */
    squid_metalio_plus_config_t board_config = {.vcom_millivolts = stored_vcom_millivolts};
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

    /* What the glass shows at boot is unknown. The first update must use
     * SQUID_UPDATE_DRIVE_ALL_PIXELS so every pixel is driven; the assumed
     * level only picks which table rows (from black) those drives use. */
    squid_engine_fill_glass_state(engine, SQUID_LEVEL_BLACK);
}
```

**One update:** images are 4-bit, `width / 2 * height` bytes, 0 = black,
15 = white, and must start at a 4-byte aligned address.

```c
squid_err_t display_show(const uint8_t* image, int mode, unsigned flags) {
    squid_err_t result = power.power_on(power.context); /* powers off again if it fails */
    if (result != SQUID_OK) return result;
    power.set_output_enable(power.context, true);

    squid_frame_sink_t sink = squid_scan_sink(scan);
    squid_update_request_t request = {
        .target_image = image,
        .waveform = squid_waveform_metalio(),
        .mode = mode,              /* SQUID_MODE_GC16 (16 greys) or SQUID_MODE_DU (fast, black and white targets only) */
        .temperature_celsius = 25, /* measure it if the board can: it picks the table */
        .flags = flags,            /* 0: only changed pixels are driven */
    };
    squid_update_stats_t stats = {0};
    result = squid_engine_update(engine, &request, &sink, &stats);
    /* A power fault during the update means the panel was driven wrongly. */
    if (result == SQUID_OK) result = power.check_power(power.context);

    power.set_output_enable(power.context, false);
    squid_err_t off_result = power.power_off(power.context); /* an error: the rails may still be up */
    return result == SQUID_OK ? off_result : result;
}
```

If an update fails, the panel may show neither the old image nor the new one
(`stats.frames_scanned` says whether anything reached it). Make the next
update a GC16 with `SQUID_UPDATE_DRIVE_ALL_PIXELS`.

A display layer that updates often can keep the panel powered between updates
(powering on takes about 85 ms on the tested board), as long as it powers off after a
short idle time and calls `check_power` before each update. A panel must never
stay powered without being scanned for long.

**Rules:**

- One update at a time per engine, and one task at a time on a scan backend.
- `request.area` limits an update to a rectangle (widened horizontally to
  multiples of 8 pixels); pixels outside it are not driven and keep their
  glass state.
- `SQUID_UPDATE_TARGET_IS_ONE_ROW` takes one row as the target of every row
  (a clear to one level without a full image).
- `SQUID_UPDATE_START_ALL_TRANSITIONS_AT_ONCE` starts every pixel's drive in
  the first frame instead of after the table's leading idle frames. Each pixel
  still gets its exact table sequence, so the drive (and its DC balance) is
  unchanged; only when it happens moves.
- Tables with per-phase times are refused (`SQUID_ERR_ARG`): squid scans every
  frame at the panel's one frame period. Among the bundled tables this
  concerns epdiy's ED047TC1 (all of it) and two temperature ranges of its
  ED047TC2 (see `squid_epdiy_waveforms.h`).

To support other hardware, see [docs/adding-a-board.md](docs/adding-a-board.md).

## Known limits

- **Tested on one board with one panel.** Check another panel's timing and
  VCOM as [adding a board](docs/adding-a-board.md) describes before powering it.
- **Panels:** the scan backend drives an 8-bit data bus and widths that are a
  multiple of 16 pixels (32 with a transition buffer).
- **LCD_CAM is squid's alone.** The scan cannot share it with esp_lcd or a
  camera driver; `squid_scan_create` returns `SQUID_ERR_STATE` then.
- **ESP32-S3:** planned; no scan backend yet (see "Supported hardware").
- **Private ESP-IDF parts.** The scan backend uses private ESP-IDF headers and
  the layout of its DMA list items. It checks that layout when the scan is
  created, but a newer ESP-IDF may still need changes here.
- **Slow rendering lengthens an update.** If a frame is not ready in time, the
  scan plays a frame of holds instead. No pixel is driven too long, but the
  update takes one frame more (`late_frames` counts them).
- **Interrupt latency.** Writing a rendered frame back from the cache goes
  through `esp_cache_msync`, which masks interrupts on that core while it
  works. Code that needs very low latency belongs on the other core.
- **Pin levels after a stalled scan.** If the scan hardware stalls, squid stops
  it and returns `SQUID_ERR_TIMING` (`squid_engine_update` then returns
  `SQUID_ERR_SINK`, as for every scan error). The levels the panel pins stop at have
  not been measured, so switch the panel's outputs and power off on any
  error, as the example above does.

## How an update works

1. Compare the target image with the believed glass state: dirty rows and the
   set of transitions (target level, current level) present.
2. Plan: merge consecutive waveform phases that drive the present transitions
   alike into runs, and drop idle phases at the start (trailing hold phases
   are kept). A run is rendered once and scanned `frame_count` times (on
   hardware, the same DMA list played again).
3. Render each run into packed 2-bit drive codes; rows with nothing to drive
   point at one shared all-hold row.
   With a row copier (`squid_engine_config_t.row_copier`, on ESP32 the GDMA
   copier in `squid_dma_copier.h`), bands of transition rows are copied from
   PSRAM into a small internal-RAM ring while the band before is rendered,
   so the render kernel never waits on PSRAM.

The planned path is tested to give a pixel-identical simulated result to
rendering every phase.

## License

squid's own code is **MIT** (`LICENSE`). It compiles in waveform data from
other projects, each with its license and origin next to it:

| Folder | License |
|---|---|
| `third_party/metalio_waveforms/` | MIT; the gray8 tables Apache-2.0 |
| `third_party/epdiy_waveforms/` | LGPL-3.0 |
| `third_party/epdiy_types/` | LGPL-3.0 (declarations only, no code) |

A program that uses none of epdiy's tables can leave
`src/waveforms/epdiy_tables.c` out of its build; nothing else needs it.

## Conventions

- 4-bit images: two pixels per byte, even pixel in the low nibble, 0 = black, 15 = white.
- Drive-code packing on the bus is a board setting (`squid_code_packing_t`).
- Code style: descriptive names, no single-letter identifiers, every file and
  public function documented.
