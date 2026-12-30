# Adding a board

SQUID splits a display into four parts. Only the last two are specific to a
board:

| Part | Where | Board-specific? |
|---|---|---|
| Update engine (analysis, plan, render) | `src/core/` | no: it only sees images, a waveform and a frame sink |
| Scan backend (LCD_CAM, GDMA, MCPWM) | `src/esp32/scan_*` | no: it takes a panel timing and a pin list |
| Panel timing and waveform | `src/core/panels.c`, `third_party/` | per panel |
| Power, output enable, pins, bus packing | a board file | yes |

All of it goes into one constant, a `squid_board_t`
(`include/squid/squid_board.h`), which `squid_display_create()` takes. It can
live in your project; SQUID needs no change for a new board. The README has an
example.

| `squid_board_t` field | Section below |
|---|---|
| `panel` | 1. Panel timing |
| `pins`, `packing` | 2. Pins, 3. Bus packing |
| `prepare`, `create_power` | 4. Panel power |
| `get_waveforms`, `read_temperature` | 5. A waveform |
| `context` | passed to the board's functions; for a board with state of its own |

`examples/common/` has the board SQUID is tested on, as an example. No board is
part of the library.

## What a board provides

### 1. Panel timing

A `squid_panel_timing_t` (`include/squid/squid_timing.h`): size, bus width,
pixel clock, latch and porch clocks, lead-in and trailing lines, and the
panel's limits. Use a preset from `src/core/panels.c` if your glass has one;
otherwise add one there. Write down where every number comes from (datasheet
section, or a measurement). Numbers copied from another driver are not a
source.

The scan backend takes an 8-bit bus and needs at least one lead-in and one
trailing line. For the display object, the width must be a multiple of 32 pixels
and width x height a multiple of 64. (The scan backend alone takes widths that
are a multiple of 16.)

`squid_timing_derive` turns the timing into the real line and frame times for
the chip's clock and reports every limit it breaks. Add a host test that the
new preset derives without errors, like the ones in `test/test_timing.c`.

### 2. Pins

A `squid_scan_pins_t` (`include/squid/squid_scan.h`): data lines D0 first, then
XCL, XLE, XSTL, SPV and CKV. Data lines on the chip's direct LCD pads (on the
ESP32-S31, GPIO8..15) bypass the GPIO matrix; other pins
are routed through it, and on the ESP32-S3 all of them.

### 3. Bus packing

`squid_code_packing_t` (`include/squid/squid_types.h`): which bits of a data
byte carry the first of its four pixels. This depends on how the board wires
D0..D7 to the panel. A wrong packing reverses the pixel order inside each
group of four, which features four or more pixels wide (like the alignment
pattern's borders) do not show. Check it with a one-pixel-wide line at a known
column, such as column 1.

### 4. Panel power

`prepare` runs first. It switches the panel's output enables off and makes the
power supply reachable: pins, I2C bus, an I/O expander. It is optional.

The display uses any power supply through a `squid_power_ops_t`
(`include/squid/squid_power.h`): a set of functions and a `context` pointer that
is passed to each of them. `create_power` creates the supply and fills that in.

With a TPS65185 power chip, call SQUID's driver
(`include/squid/squid_tps65185_power.h`). Give it register access and three
functions (drive the control lines, read PWR_GOOD, switch the output enables),
and it does the sequencing, the safety rules below and VCOM calibration:

```c
static squid_err_t create_power(void* context, const squid_power_options_t* options,
                                squid_power_ops_t* power_out) {
    return squid_tps65185_create_ops(&power_chip, options, power_out);
}
```

For another power chip, write a driver of the same shape: its own settings type,
and a create function that allocates its state, points `context` at it and sets
the functions. It can live in your project. `options` holds the VCOM to drive
and the longest time the display may keep the panel powered. The functions:

| Operation | Must |
|---|---|
| `power_on` | bring up the rails and VCOM in the power chip's order, wait until every rail reports good, and leave the outputs disabled. If it fails, leave the panel unpowered. |
| `power_off` | disable the outputs first, then drop VCOM and the rails. Always safe to call, also when already off. Return an error if the rails may still be up: the display then calls it again until it succeeds. |
| `set_output_enable` | drive the source drivers' output enable (XOE) and the gate drivers' MODE. Return an error if the lines may not have changed: when enabling, the update then fails instead of counting as shown. |
| `check_power` | return `SQUID_ERR_POWER` if the panel is off or the power chip has reported a fault since the last check, powering off in that case. May be NULL if the board cannot tell. |
| `set_vcom_enabled` | off: disable the outputs, then switch VCOM off, with the rails kept up. On: switch VCOM on and leave the outputs disabled. Optional: without it, the rails are not held between updates. |
| `set_vcom_millivolts`, `measure_vcom` | drive a VCOM, and measure the panel's. Optional: without them, calibration is not supported. |
| `destroy` | free what `create_power` allocated, with the panel powered off. Optional. |

The safe order of one update is in the header comment of `squid_power.h`.

### 5. A waveform

Waveform tables belong to a panel's film, not to a board: each set of tables
in `third_party/` is for the panel its `PROVENANCE.md` names. Another panel
needs its own tables, ideally from the panel or board maker. SQUID does not
derive tables.

`get_waveforms` returns the tables for full, partial and fast refreshes (only
the first is required). `read_temperature` selects the table's temperature range;
without it, 25 °C is assumed.

A table may give each phase its own row on-time (`phase_times`). SQUID scans
every frame alike and refuses such a table (`SQUID_ERR_ARG`).

## Safety rules for the power code

A panel left powered while nothing scans it sits at a DC voltage, which can
damage it. SQUID guards against this in these ways. A new
board should do the same:

- **Switch the power chip off when the board is created.** If the power
  chip's control lines keep their state through an ESP32 reset (an I/O
  expander does), a crash while powered would otherwise leave the rails on
  with no scan.
- **A power-on time limit.** A timer powers the panel off if it stays on
  longer than `power_on_limit_ms`, in case the display layer never does. A
  display asks for its hold time plus 30 s.
- **VCOM off while the rails are held.** Keeping the rails up between updates
  saves the power-up time, but only with the outputs disabled and VCOM off, so
  that no voltage sits on the glass
  (`squid_tps65185_power_set_vcom_enabled()`). Check on the board that VCOM
  really falls to about 0 V: some power chips need a pin wired to discharge it.
- **Outputs off before the rails drop**, for at least the time the panel's
  datasheet gives.
- **Power off on any error.** That includes a failed power-on: SQUID's
  TPS65185 driver retries a full power cycle up to three times, then stays off.
- **Power off before sleep and restarts.** Call `squid_display_power_off()`, and
  check its result, before deep sleep, a light sleep the application starts
  itself, or a restart. No timer runs then, and an I/O expander keeps the rails
  on.
- **Do not repeat a failing update without a pause.** Each attempt can drive the
  panel part of the way, and the missing part leaves a DC voltage behind.

SQUID's display object and TPS65185 driver do all of this, except the last two,
which are the application's. Its register access goes through two
functions, so it works over ESP-IDF I2C (`squid_tps65185_i2c.h`) or a bus
that another driver owns. Reading the fault bits clears them, so `check_power`
must not run during a VCOM measurement, which waits for a bit in the same
register.

## Bring-up order

Go to the next step only when the one before it passes.

1. **Host:** the panel preset derives without timing errors (`ctest`).
2. **Power off:** adapt `examples/scan_bringup`. It runs with the rails off,
   so nothing can reach the panel. It checks that the power chip answers
   (standby only), that the scan sends exactly the expected lines and frames,
   and that CKV pulses once per line in the right place. Check the signals
   with a logic analyser too, against the panel datasheet's timing figures.
3. **VCOM:** adapt `examples/first_light`, set `FIRST_LIGHT_TEST` to 2 at the
   top of its main file and build it. It measures the panel's VCOM and draws
   nothing. VCOM is different for every panel, so a product should measure
   and store it (or store the value printed on the panel's label).
4. **First picture:** set `FIRST_LIGHT_TEST` back to 0. The example measures
   VCOM, then clears to white and
   draws an alignment pattern: a border on all four sides, a large square at
   row 0 and column 0, a small one at the far corner, a 16-step grey ramp and
   a checkerboard. A cut border means a row or column offset. Check the
   packing as described above.

Until a board has passed these steps on real hardware, mark it untested in
the README's hardware table.
