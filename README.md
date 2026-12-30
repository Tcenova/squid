# SQUID

**S**can-**Q**ueued **U**ltra-fast **I**nk **D**river.

Raw-parallel e-paper scan driver for the ESP32-S31 and the ESP32-S3 (ESP-IDF),
designed to keep the CPU out of the scan timing: frames are rendered ahead and
scanned by LCD_CAM + DMA, with the gate clock from MCPWM.
C prefix: `squid_` (macros `SQUID_`).

**Status:** runs on the Metalio E-Ink4-Plus (ESP32-S31) as the display driver
of a CrossPoint Reader build: exact 85 Hz frames, 16 grey levels, VCOM
calibration.

## Supported hardware

| Chip | Status |
|---|---|
| ESP32-S31 | Tested on the Metalio E-Ink4-Plus (1216 x 684 panel, called ED047TC2 or E0470A14-AF by the vendor; TPS65185 power chip). |
| ESP32-S3 | Tested on the LilyGo T5S3 (960 x 540 panel ED047TC2, TPS65185 power chip). An interrupt copies the rows to internal RAM on this chip, see [hardware accelerators](docs/hardware.md#the-esp32-s3s-feed-the-bounce-ring). The vector kernels passed `benchmarks/kernels` on it. No board file for it in the examples yet. |

## Layout

| Path | What |
|---|---|
| `include/squid/` | public headers |
| `src/core/` | portable core: waveform access, row kernels, frame planner, update engine, timing model, panel presets; its headers (`kernels.h`, `plan.h`) are internal |
| `src/arch/` | the vector kernels in assembly, one folder per chip |
| `src/display.c` | the display object, on top of the parts below |
| `src/power/` | power chip drivers (TPS65185) |
| `src/esp32/` | code for the ESP32's own hardware: scan backend, DMA row copier |
| `src/waveforms/` | access to the vendored waveform tables |
| `src/sim/` | host-only simulator, PNG and VCD writers |
| `third_party/epdiy_waveforms/` | epdiy's waveform tables (as shipped in Metalio's firmware), copied verbatim; LGPL-3.0 (used by host tests and tools), see `PROVENANCE.md` |
| `third_party/epdiy_types/` | epdiy's declarations of the waveform data types (no code); LGPL-3.0, see `PROVENANCE.md` |
| `third_party/metalio_waveforms/` | Metalio's own waveform additions (`my_waveform*`) and mindreset's gray8 tables, copied verbatim; MIT (Metalio) and Apache-2.0 (gray8), see `PROVENANCE.md` |
| `test/` | host unit tests (`ctest`) |
| `test/platformio/` | builds SQUID as a PlatformIO library (compile only) |
| `examples/host_sim/` | simulates GC16 and DU updates on the 1216 x 684 panel, writes PNGs and a VCD |
| `examples/common/metalio_plus/` | the board file of the examples below; not part of the library |
| `examples/display/` | ESP32-S31, Metalio E-Ink4-Plus: the display object: a full image, then partial and fast updates |
| `examples/first_light/` | ESP32-S31, Metalio E-Ink4-Plus: first panel-powered run: measure VCOM, clear to white, draw an alignment pattern |
| `examples/scan_bringup/` | ESP32-S31, Metalio E-Ink4-Plus: scan backend checks with the panel power off |
| `benchmarks/host_render/` | render cost on the host (ratios between versions, not target numbers) |
| `benchmarks/kernels/` | on-target check and timing of the row kernels |
| `tools/waveform_report.c` | prints what a waveform table does to each grey level |
| `tools/doc_data.c`, `tools/doc_figures.py` | generate the figures in `docs/figures/` from SQUID's own code |
| `tools/check_library_sources.py` | checks that `library.json` and `CMakeLists.txt` build the same files |
| `docs/` | [how SQUID works](docs/architecture.md), [hardware accelerators](docs/hardware.md), [adding a board](docs/adding-a-board.md) |
| `.github/workflows/` | CI: host build with warnings as errors, unit tests, simulator run, vendored-file checksums, matching source lists, documentation figures up to date; ESP-IDF builds of the examples and the kernel benchmark; PlatformIO builds |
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

## Add SQUID to a project

- **ESP-IDF:** SQUID is a component (`idf_component.yml`, `CMakeLists.txt` at
  the top level). Put the repository (for example as a git submodule) in your
  project's `components/` directory, or add its path to `EXTRA_COMPONENT_DIRS`
  as the examples do. Keep the directory name `squid`: ESP-IDF names a
  component after its directory.
- **PlatformIO:** `library.json` selects the files to build; add the repository as
  a library (`lib_deps` with a path or git URL). It needs PlatformIO Core 6.2 or
  newer. The official `espressif32` platform (9.0.0) has no ESP32-S31 yet, so use
  pioarduino's (61.04.00): `test/platformio/platformio.ini` is a working setup.
- **Requirements:** ESP-IDF 6.1.1 or newer (6.1.0 has only preview support for
  the ESP32-S31 and does not build SQUID; the pre-6.1.1 snapshot in pioarduino
  61.04.00-RC1 does and is tested too); in PlatformIO also ESP-IDF 5.5, for the
  ESP32-S3 only (6.1.1 and 5.5.5 both ran on the T5S3). PSRAM enabled
  (`CONFIG_SPIRAM=y`, `CONFIG_SPIRAM_USE_MALLOC=y`) for the image and frame
  buffers. The examples' `sdkconfig.defaults` show a working set.

## Using SQUID

Describe the board once, create a display, and update it. Calls that can fail
return a `squid_err_t`; check them in real code.

**The board** is one constant: the panel, its wiring, its power supply and a few
functions. This one has a TPS65185 power chip, which SQUID has a driver for:

```c
#include "squid/squid_display.h"
#include "squid/squid_tps65185_power.h"

/* Board functions; `context` is whatever the description passes. */
static squid_err_t read_chip(void* context, uint8_t reg, uint8_t* value_out);
static squid_err_t write_chip(void* context, uint8_t reg, uint8_t value);
static squid_err_t set_lines(void* context, bool wakeup, bool power_up, bool vcom);
static squid_err_t read_power_good(void* context, bool* good_out);
static squid_err_t set_output_enable(void* context, bool enabled); /* XOE and MODE */

static squid_err_t get_waveforms(void* context, squid_display_waveforms_t* waveforms_out) {
    waveforms_out->full = my_panel_waveform; /* `partial` and `fast` are optional */
    return SQUID_OK;
}

static const squid_tps65185_power_config_t power_chip = {
    .chip = {.read_register = read_chip, .write_register = write_chip},
    .set_control_lines = set_lines,
    .read_power_good = read_power_good,
    .set_output_enable = set_output_enable,
    .vcom_millivolts = 1500, /* used until the panel's own is known */
};

static squid_err_t create_power(void* context, const squid_power_options_t* options,
                                squid_power_ops_t* power_out) {
    return squid_tps65185_create_ops(&power_chip, options, power_out);
}

static const squid_board_t board = {
    .panel = &squid_panel_ED047TC1,
    .pins = {
        .data_gpios = {8, 9, 10, 11, 12, 13, 14, 15},
        .pixel_clock_gpio = 16,
        .latch_enable_gpio = 17,
        .start_line_gpio = 4,
        .gate_start_gpio = 35,
        .gate_clock_gpio = 40,
    },
    .packing = SQUID_PACKING_FIRST_PIXEL_HIGH_BITS,
    .create_power = create_power,
    .get_waveforms = get_waveforms,
};
```

For another power supply, `create_power` fills in `power_out` with functions of
its own ([Adding a board](docs/adding-a-board.md#4-panel-power)). `.prepare` and
`.read_temperature` are optional.

**The display:** images are 4-bit, `width / 2 * height` bytes, 0 = black,
15 = white, and must start at a 4-byte aligned address.

```c
squid_display_t* display;
squid_display_config_t config = {
    .board = &board,
    .vcom_millivolts = stored_vcom, /* 0: the board's default */
    .power_hold_ms = 30000,         /* rails up, VCOM off, for a quick next update */
};
squid_display_create(&config, &display);

if (!stored_vcom) {
    squid_display_calibrate_vcom(display, &stored_vcom); /* per panel: store it */
}
squid_display_update(display, image, SQUID_REFRESH_FULL, NULL);
squid_display_update(display, next_image, SQUID_REFRESH_PARTIAL, NULL);

squid_display_power_off(display); /* before sleep or a restart; check the result */
```

| Refresh | Drives | Mode |
|---|---|---|
| `SQUID_REFRESH_FAST` | changed pixels, to black or white only | DU |
| `SQUID_REFRESH_PARTIAL` | changed pixels | GC16 |
| `SQUID_REFRESH_FULL` | every pixel | GC16 |
| `SQUID_REFRESH_CLEAR` | every pixel to white, then to the image | GC16 twice |

The display powers the panel up and down, checks it for faults, and drives every
pixel again when it cannot know what the glass shows: on the first update, after
a failed one, and after a calibration.

**The parts underneath** (`squid_engine.h`, `squid_scan.h`, `squid_power.h`) can
be used directly for partial areas, other waveform modes or banded rendering, as
`examples/first_light` does. Then powering the panel, checking it, and driving
every pixel after a failure are up to you.

**Rules for the parts:**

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
- Tables with per-phase times are refused (`SQUID_ERR_ARG`): SQUID scans every
  frame at the panel's one frame period. Among the bundled tables this
  concerns epdiy's ED047TC1 (all of it) and two temperature ranges of its
  ED047TC2 (see `squid_epdiy_waveforms.h`).

To support other hardware, see [docs/adding-a-board.md](docs/adding-a-board.md).

## Known limits

- **Tested on one board with one panel per chip.** Check another panel's timing
  and VCOM as [adding a board](docs/adding-a-board.md) describes before powering it.
- **Panels:** the scan backend drives an 8-bit data bus and widths that are a
  multiple of 16 pixels. The display object needs a multiple of 32, and
  width x height a multiple of 64.
- **LCD_CAM is SQUID's alone.** The scan cannot share it with esp_lcd or a
  camera driver; `squid_scan_create` returns `SQUID_ERR_STATE` then.
- **No automatic light sleep while a display exists.** The CKV timer holds
  ESP-IDF's lock against it (with `CONFIG_PM_ENABLE`).
- **ESP32-S3: rows are copied by an interrupt.** It takes 21 % of one core while
  every row of the T5S3's panel drives, 7 % while all of them hold. It runs on the
  core that called `squid_scan_create`. If interrupts are off there for longer than about
  0.7 ms (at 960 pixels and 20 MHz), rows are lost: the rest of the stream holds,
  and the scan returns `SQUID_ERR_TIMING`.
- **ESP32-S3: flash writes delay an update.** PSRAM cannot be read during one, so
  the rows left out are driven by scanning the frame again. No drive is lost,
  but dark and middle grey levels get lighter when it happens often: by 12 to
  16 % of black to white after 80 to 90 extra frames in one update.
- **ESP32-S3: an empty LCD FIFO is not noticed.** The chip does not report it.
- **ESP32-S3: panel size.** A row may be up to 4,032 pixels long. A panel may have up
  to 2,048 rows, and a frame needs more than 48 lines (three blocks).
  `CONFIG_FREERTOS_SMP` is not supported.
- **Private ESP-IDF parts.** The scan backend uses private ESP-IDF headers and
  the layout of its DMA list items. It checks that layout when the scan is
  created, but a newer ESP-IDF may still need changes here.
- **Slow rendering lengthens an update.** If a frame is not ready in time, the
  scan plays a frame of holds instead. No pixel is driven too long, but the
  update takes one frame more (`late_frames` counts them).
- **ESP32-S31: interrupt latency.** Writing a rendered frame back from the cache
  goes through `esp_cache_msync`, which masks interrupts on that core while it
  works. Code that needs very low latency belongs on the other core.
- **Pin levels after a stalled scan.** If the scan hardware stalls, SQUID stops
  it and returns `SQUID_ERR_TIMING` (`squid_engine_update` then returns
  `SQUID_ERR_SINK`, as for every scan error). The levels the panel pins stop at have
  not been measured, so switch the panel's outputs and power off on any
  error, as the display does.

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

SQUID's own code is **MIT** (`LICENSE`). It includes waveform data from
other projects, each with its license and origin next to it:

| Folder | License |
|---|---|
| `third_party/metalio_waveforms/` | MIT; the gray8 tables Apache-2.0 |
| `third_party/epdiy_waveforms/` | LGPL-3.0 |
| `third_party/epdiy_types/` | LGPL-3.0 (declarations only, no code) |

epdiy's tables are only compiled for the host tests and tools. A program that
wants them adds `src/waveforms/epdiy_tables.c` to its own build, and then has to
meet the LGPL-3.0. Among other things that means shipping its text and the text
of the GPL-3.0 it builds on, both in `third_party/epdiy_waveforms/`.

## Conventions

- 4-bit images: two pixels per byte, even pixel in the low nibble, 0 = black, 15 = white.
- Drive-code packing on the bus is a board setting (`squid_code_packing_t`).
- Code style: descriptive names, no single-letter identifiers, every file and
  public function documented.
