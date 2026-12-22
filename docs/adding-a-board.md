# Adding a board

squid splits a display into four parts. Only the last two are specific to a
board:

| Part | Where | Board-specific? |
|---|---|---|
| Update engine (analysis, plan, render) | `src/core/` | no: it only sees images, a waveform and a frame sink |
| Scan backend (LCD_CAM, GDMA, MCPWM) | `src/esp/scan_lcd.c` | no: it takes a panel timing and a pin list |
| Panel timing and waveform | `src/core/panels.c`, `third_party/` | per panel |
| Power, output enable, pins, bus packing | a board file | yes |

The Metalio E-Ink4-Plus board (`include/squid/boards/squid_board_metalio_plus.h`,
`src/esp/board_metalio_plus.c`) is the reference for everything below. It is
the only board tested so far.

## What a board provides

### 1. Panel timing

A `squid_panel_timing_t` (`include/squid/squid_timing.h`): size, bus width,
pixel clock, latch and porch clocks, lead-in and trailing lines, and the
panel's limits. Use a preset from `src/core/panels.c` if your glass has one;
otherwise add one there. Write down where every number comes from (datasheet
section, or a measurement). Numbers copied from another driver are not a
source.

`squid_timing_derive` turns the timing into the real line and frame times for
the chip's clock and reports every limit it breaks. Add a host test that the
new preset derives without errors, like the ones in `test/test_timing.c`.

### 2. Pins

A `squid_scan_pins_t` (`include/squid/squid_scan.h`): data lines D0 first, then
XCL, XLE, XSTL, SPV and CKV. Data lines on the chip's direct LCD pads (on the
ESP32-S31, GPIO8..15, which the Plus uses) bypass the GPIO matrix; other pins
are routed through it.

### 3. Bus packing

`squid_code_packing_t` (`include/squid/squid_types.h`): which bits of a data
byte carry the first of its four pixels. This depends on how the board wires
D0..D7 to the panel. A wrong packing reverses the pixel order inside each
group of four, which features four or more pixels wide (like the alignment
pattern's borders) do not show. Check it with a one-pixel-wide line at a known
column, such as column 1.

### 4. Board operations

A `squid_board_ops_t` (`include/squid/squid_board.h`):

| Operation | Must |
|---|---|
| `power_on` | bring up the rails and VCOM in the power chip's order, wait until every rail reports good, and leave the outputs disabled. If it fails, leave the panel unpowered. |
| `power_off` | disable the outputs first, then drop VCOM and the rails. Always safe to call, also when already off. |
| `set_output_enable` | drive the source drivers' output enable (XOE) and the gate drivers' MODE. |
| `check_power` | return `SQUID_ERR_POWER` if the panel is off or the power chip has reported a fault since the last check, powering off in that case. May be NULL if the board cannot tell. |

The safe order of one update is in the header comment of `squid_board.h`.

### 5. A waveform

Waveform tables belong to a panel's film, not to a board: the Metalio tables
in `third_party/metalio_waveforms` are for the Plus glass (E0470A14_AF). Another
panel needs its own tables, ideally from the panel or board maker. squid does
not derive tables.

## Safety rules for the power code

A panel left powered while nothing scans it sits at a DC voltage, which can
damage it. The Plus board guards against this in four ways. A new board should
do the same:

- **Switch the power chip off when the board is created.** On the Plus the
  port expander keeps its outputs through an ESP32 reset, so a crash while
  powered would otherwise leave the rails on with no scan.
- **A power-on time limit.** A timer powers the panel off if it stays on
  longer than `power_on_limit_ms`, in case the display layer never does.
- **Outputs off before the rails drop.** The Plus waits at least 12 µs
  (E0470A14-AF datasheet, section 6.1). Use your panel's figure.
- **Power off on any error.** That includes a failed power-on: the Plus retries
  a full power cycle up to three times, then stays off.

For a TPS65185 power chip, use `include/squid/squid_tps65185.h`. It reaches
the chip through two register functions, so it works over ESP-IDF I2C
(`squid_tps65185_on_i2c_device`) or a bus that another driver owns. Its
fault bits (`SQUID_TPS65185_INTERRUPT_1_FAULTS`, `..._2_FAULTS`) are taken from
datasheet SLVSAQ8G section 8.3.8. They are cleared when read, so `check_power`
must not run during a VCOM measurement, which waits for a bit in the same
register.

## Where the files go

- `include/squid/boards/squid_board_<board>.h`: pins, the config struct, the
  create and destroy functions, and functions returning the board's
  `squid_board_ops_t`, panel timing and `squid_scan_pins_t`.
- `src/esp/board_<board>.c`: the implementation.
- Add the source file to `SQUID_ESP_SOURCES` in `CMakeLists.txt`.
  `library.json` already builds every file in `src/esp/`.

## Bring-up order

Go to the next step only when the one before it passes.

1. **Host:** the panel preset derives without timing errors (`ctest`).
2. **Power off:** adapt `examples/scan_bringup`. It runs with the rails off,
   so nothing can reach the panel. It checks that the power chip answers
   (standby only), that the scan sends exactly the expected lines and frames,
   and that CKV pulses once per line in the right place. Check the signals
   with a logic analyser too, against the panel datasheet's timing figures.
3. **First picture:** adapt `examples/first_light`. It clears to white and
   draws an alignment pattern: a border on all four sides, a large square at
   row 0 and column 0, a small one at the far corner, a 16-step grey ramp and
   a checkerboard. A cut border means a row or column offset. Check the
   packing as described above.
4. **VCOM:** build `examples/first_light` with `FIRST_LIGHT_TEST=2`. It
   measures the panel's VCOM. Put the value in the board config (VCOM is
   different for every panel, so a product should measure and store it).

Until a board has passed these steps on real hardware, mark it untested in
the README's hardware table.
