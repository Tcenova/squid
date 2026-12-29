# Hardware accelerators

SQUID keeps the CPU out of the panel timing. Peripherals generate every
panel signal and move every byte of pixel data; the CPU only renders frames
and rewrites DMA list entries. This page explains each peripheral SQUID uses,
what it does there, and why. [How SQUID works](architecture.md) explains the
update flow around them.

The scan backend (`src/esp32/`) exists for the **ESP32-S31 only**. On other
targets it compiles to a stub that returns `SQUID_ERR_UNSUPPORTED`.

| File | What is in it |
|---|---|
| `scan_lcd.c` | the same on every chip: clocks, timing, CKV, the frame queue, the choice of the next frame |
| `scan_feed_direct.c` | the ESP32-S31's **feed**: how a frame's rows get to LCD_CAM. The DMA reads them where they are, also in PSRAM |
| `scan_internal.h` | the interface between the two; another chip brings its own feed |
| `scan_chip.h` | registers and names that differ between chips |

| Peripheral | Used for | CPU work | Code |
|---|---|---|---|
| LCD_CAM (RGB mode) | XCL, XLE, XSTL, SPV and the data bus | none per line | `scan_lcd.c` |
| GDMA, AXI | feeds LCD_CAM from DMA lists; repeats frames | row addresses written once per rendered frame | `scan_feed_direct.c` |
| GDMA interrupt (EOF mark) | the stream's decision point, once per frame | a few loads and one store | `scan_feed_direct.c` |
| MCPWM timer | CKV, restarted by every XLE | none per line | `scan_lcd.c` |
| GPIO matrix | routes the signals; connects CKV only during a scan | none | `scan_lcd.c` |
| PIE vector unit | the render and analysis kernels | the rendering itself, 32 pixels per step | `src/arch/` |
| GDMA async memcpy (optional) | copies transition rows from PSRAM to internal RAM | none while copying | `dma_copier.c` |
| TPS65185 power chip (I2C) | panel rails, VCOM, faults, temperature | I2C register accesses per update | `src/power/`, board file |
| PCNT, MCPWM capture | bring-up checks only | — | `examples/scan_bringup` |

## Signal flow

```mermaid
flowchart LR
    subgraph psram["PSRAM"]
        frames["Frame buffers<br/>(rows of drive codes)"]
    end
    subgraph sram["Internal RAM"]
        lists["DMA lists<br/>3 slot lists + 1 all-hold list"]
        zero["Shared block<br/>of zero rows"]
    end
    gdma["GDMA (AXI)<br/>channel"]
    lcd["LCD_CAM<br/>RGB mode"]
    mcpwm["MCPWM timer 0<br/>+ 2 comparators"]
    matrix["GPIO matrix"]
    panel[("Panel<br/>source and gate drivers")]
    isr["Decision-point<br/>interrupt"]

    lists -->|"item: address + length"| gdma
    frames -->|"row data"| gdma
    zero -->|"hold rows"| gdma
    gdma -->|"bytes"| lcd
    gdma -.->|"EOF mark at 90 %"| isr
    isr -.->|"rewrites the last link"| lists
    lcd -->|"D0..D7, XCL, XSTL, SPV"| panel
    lcd -->|"XLE (HSYNC)"| matrix
    matrix -->|"XLE"| panel
    matrix -->|"XLE read back:<br/>restarts the timer"| mcpwm
    mcpwm -->|"CKV"| matrix
    matrix -->|"CKV"| panel
```

## LCD_CAM in RGB mode

LCD_CAM is the ESP32's parallel display interface. In RGB mode it produces a
pixel clock, a data bus, and the line and frame sync signals of a video
display. A raw e-paper panel needs almost the same signals under other
names:

| LCD_CAM signal | Panel signal | Use |
|---|---|---|
| PCLK | XCL | source driver clock: one byte (4 pixels) per clock |
| DATA0..7 | D0..D7 | drive codes, 2 bits per pixel |
| DE (data enable) | XSTL | low while a row's data is on the bus |
| HSYNC | XLE | latches the row into the source driver outputs |
| VSYNC | SPV | gate driver start pulse, once per frame |

The line shape is programmed once from the derived timing: XLE width, back
porch, width / 4 data clocks and the front porch. So is the frame: one SPV
line, the data lines (lead-in, panel rows, trailing) and one final line. The
peripheral then runs the panel timing without the CPU.

Some details matter:

- **Auto-next-frame.** With this bit set, LCD_CAM starts the next frame as
  soon as one ends. The stream sets it at the start and clears it at the
  decision point of the last frame, so frames follow each other with no gap.
- **HSYNC position.** SPV (VSYNC) changes at the start of a line. The gate
  driver needs SPV to be stable for a setup time before CKV falls (at least
  100 ns for the example panel, from the datasheet of a related panel). SQUID moves
  XLE (HSYNC) far enough into the line with the HSYNC position register for
  about 400 ns of setup; CKV falls just after XLE starts. (At 20 MHz that is
  7 clocks, for 412 ns.)
- **Data phase only.** Each pixel clock carries one byte, with no dummy byte
  before the data.
- **Clock gate.** The S31's LCD_CAM has a second clock gate and divider in
  its own LCD_CLOCK register that ESP-IDF 6.1 leaves at reset values (clock
  off, divide by 4). SQUID sets them itself.
- **Interrupts.** A frame-end interrupt (VSYNC end) collects frame timing
  statistics and stops the stream cleanly. The same interrupt counts FIFO
  underruns, which should never happen. If one does, the panel has received
  wrong data: the stream still ends with its all-hold frame, and the update
  returns an error (`SQUID_ERR_SINK` from the engine, `SQUID_ERR_TIMING` from
  the scan).

## GDMA and the DMA lists

LCD_CAM gets its data from a GDMA channel on the AXI bus, which can read
PSRAM directly. GDMA follows a **linked list** of items. Each item holds a
control word (length, flags), a buffer address and a link to the next item.

SQUID builds four lists when the scan is created, in internal RAM:

- **Three slot lists**, one per queue slot. Each has one item per data
  line, each pointing at one row (width / 4 bytes). Queueing a frame writes
  the panel rows' addresses straight into the items' address fields. The
  lead-in and trailing items always point at the zero row.
- **One all-hold list** for filler frames. It needs no row addresses, so its
  items each read a block of up to 8 zero rows from one shared buffer.
  LCD_CAM cuts lines by its own timing, not by DMA items, so one item can
  feed several lines. In the example (690 data lines of 304 bytes) that is
  87 items instead of 690.

Rows that drive nothing in a frame all point at the same zero row. Repeating
a frame costs no memory and no CPU time: the DMA reads the same list again.

The owner check is off (`owner_check = false`), so the hardware neither
checks nor clears the items' owner bits and a list can be read any number of
times.

### The decision point

Each list has an **EOF mark** on the item 90 % of the way through the panel
rows. When the DMA finishes that item, it raises an
interrupt. The interrupt handler (`on_decision_point`, in IRAM) chooses where
the DMA goes after the current list and writes that address into the list's
last link:

```mermaid
flowchart LR
    playing["List playing now<br/>(slot or all-hold)"]
    same["The same list<br/>(repeats left)"]
    next["Next queued slot list"]
    hold["All-hold list<br/>(nothing queued: filler)"]
    stop["Stop after this frame<br/>(finish() called)"]
    playing -->|"last link rewritten<br/>at the decision point"| same
    playing --> next
    playing --> hold
    playing --> stop
```

The decision comes about 74 lines before the frame ends (1.25 ms at
85 Hz): late enough that a frame queued during most of the previous frame is
still used, and early enough that the interrupt normally finishes long before
the DMA reaches the link. The handler checks that: it reads the DMA's current
item, and if the DMA has already fetched one of the list's last two items it
leaves the link alone (the frame-end interrupt set it to the all-hold list)
and books the next frame as a filler, counted in `late_decisions`. In the all-hold list the mark sits on the last block
that ends at or before the decision line, so it never comes later than in a
slot list. The [frame figure](architecture.md#lines-and-frames) shows both
lists.

The ESP-IDF functions that edit lists live in flash and may not be called
from an interrupt. SQUID therefore writes the link field directly, at its
offset in the item (checked against a list built by ESP-IDF when the scan is
created).

### Cache write-back

Frame rows usually live in PSRAM, behind the CPU's data cache. Before a frame
is queued, `write_back_rows()` writes the rows' address ranges back to PSRAM
(`esp_cache_msync`), merged into at most 4 ranges per frame. The DMA then
reads what the CPU rendered.

## MCPWM: the gate clock

The gate driver's clock (CKV) is not an LCD_CAM signal. SQUID makes it with
an MCPWM timer:

- The timer counts up at 80 MHz (12.5 ns steps). Its period is 65,535 ticks
  (819 µs), far longer than a line.
- A **GPIO sync source** on the XLE pin resets the count to 0 on every XLE
  rising edge. So the timer restarts every line, from the line itself, and
  CKV cannot drift from the lines.
- Two comparators set CKV low just after the reset and high again after
  the derived CKV low time (1,100 ns in the example). The sync path adds
  about 4 ticks of delay (measured on the S31), which SQUID subtracts.
- Between scans, the GPIO matrix disconnects the pin from the generator and
  the pin holds its idle level (high). Before a stream starts, a software
  sync **parks** the count where no edge is due, then XLE takes over again.
  The frame-end interrupt disconnects CKV at the end of a stream, before the
  free-running timer could make a pulse of its own.

The result: CKV is low while XLE switches the source outputs, and high (a
row switched on) for the rest of the line, while the row's voltages are
stable. The
[line timing figure](architecture.md#lines-and-frames) shows both.

## PIE vector unit

The ESP32-S31 and the ESP32-S3 each have a 128-bit SIMD unit ("PIE") with
eight registers q0..q7. The instruction sets differ (`esp.*` on the S31's
RISC-V cores, `ee.*` on the S3's Xtensa cores), but SQUID's kernels only need
what both have. They are written in assembly, because GCC neither
auto-vectorizes for these units nor offers intrinsics:

| File | What |
|---|---|
| `src/core/simd.h` | the kernels' declarations, and `SQUID_USE_SIMD`, the one switch between assembly and plain C |
| `src/core/simd.c` | the C functions the engine calls, the same for every chip |
| `src/arch/esp32s3/`, `src/arch/esp32s31/` | the kernels: one folder per chip, the same function names in each |

The two versions of a kernel use the same registers and steps, so a change to
one carries over to the other. To support another chip, add a folder and name
the chip in `simd.h`. Building with `SQUID_USE_SIMD=0` uses the plain C
kernels everywhere.

`test/run_simd_kernels.py` (part of `ctest`) runs the assembly of every chip in
an interpreter and checks the results. `benchmarks/kernels` checks the kernels
against plain C on the chip itself, and times them.

**Render kernel** (`render_transitions_*.S`): 32 transition bytes in, 8 bytes of
drive codes out.

```mermaid
flowchart LR
    input["32 transition bytes<br/>(one per pixel: target and current level)"]
    widen["zip with zero:<br/>16-bit lanes"]
    gather["4 table lookups per lane<br/>(LDXQ.32 gather)"]
    combine["OR the four<br/>shifted codes"]
    pack["2 byte-unzips:<br/>low byte of each lane"]
    output["8 bytes of drive codes<br/>(4 pixels per byte)"]
    input --> widen --> gather --> combine --> pack --> output
```

The lookup tables hold each code already shifted to its place in the output
byte (one table per pixel position 0..3). The kernel therefore only gathers
and ORs: 47 vector instructions per 32 pixels, about 1.5 per pixel, against
about 7.6 per pixel for the scalar kernel on the S31.

**Analysis kernel** (`build_transitions_*.S`): 16 bytes of target image and 16 of
glass state in, 32 transition bytes out, in 13 vector instructions. One
detail: the S31's 32-bit left shift saturates (measured) and the S3's right
shift copies the sign bit, so the kernel masks before the first and after the
second.

The vector loads ignore the low address bits, and the vector unit cannot
access RTC (LP) RAM, which the heap can hand out for small blocks. So the
engine keeps its lookup tables out of RTC RAM, and builds the transitions in
plain C when an image is there or is not 16-byte aligned.

On the S31 only core 1 has the vector unit. The first vector instruction a
task runs binds that task to core 1, as ESP-IDF does for every coprocessor.
Call `squid_engine_update` from a task that may stay there.

## GDMA async memcpy: banded rendering (optional)

The transition buffer is 832 KB, so it lives in PSRAM. Each frame reads up to
all of it. Through the CPU cache those reads can stall the render kernel.

With a **row copier** (`squid_engine_config_t.row_copier`), the engine has a
second DMA channel copy bands of transition rows into a small ring in
internal RAM while it renders the band before:

```mermaid
sequenceDiagram
    participant CPU as Render kernel
    participant Copier as GDMA async memcpy
    participant Ring as Band ring (internal RAM)
    Copier->>Ring: band 1 into slot A
    Copier->>Ring: band 2 into slot B
    CPU->>Ring: wait for band 1, render it from slot A
    Copier->>Ring: band 3 into slot A (now free)
    CPU->>Ring: wait for band 2, render it from slot B
    Copier->>Ring: band 4 into slot B
    Note over CPU,Ring: only bands with rows to render are copied
```

`squid_dma_copier` implements it with ESP-IDF's `esp_async_memcpy` on an AXI
GDMA channel, which writes the cached source back before each copy. On the
ESP32-S3 the copier would use the AHB GDMA instead (built, never run).

Banded rendering is optional and off unless a copier is configured. On the
test board it made the render benchmark faster but brought no gain in a real
application, where most rows are skipped anyway. Measure before turning it
on.

## TPS65185 power chip

A panel needs several high voltages: about ±15 V for the source drivers,
about +22 V and −20 V for the gate drivers, and VCOM, a small negative
voltage set per panel. The TI TPS65185 is a common power chip for this, and
SQUID includes support for it: register access (`squid_tps65185.h`, with
`squid_tps65185_i2c.h` for ESP-IDF's I2C driver) and the sequences, fault checks
and VCOM calibration (`squid_tps65185_power.h`). SQUID reaches the chip only
through register read and write functions, so a board can put it on any I2C bus,
behind its own driver. The chip's control lines (WAKEUP, PWRUP, VCOM_CTRL) and
its PWR_GOOD output are wired by the board: they may be GPIOs or, as on the test
board, pins of an I/O expander.

SQUID uses the chip's features:

- **Power sequencing** (datasheet SLVSAQ8G): wake up, set the rail order,
  raise PWRUP, wait for PWR_GOOD, enable the rails, set VCOM, wait until
  every rail reports good.
- **VCOM switching**: VCOM can be off while the rails stay up between
  updates, which saves the power-up time of the next one.
- **Fault reporting**: the INT1 and INT2 registers latch thermal shutdown,
  undervoltage and VCOM faults, and reading them clears them. SQUID clears
  them after power-up, so `check_power()` sees only faults since then.
- **VCOM kick-back measurement** (datasheet section 8.3.7.1): the chip
  floats the VCOM pin while null frames are scanned, then converts the
  voltage the panel's backplane settles to. SQUID uses short floats at
  several start levels and fits a line through them (see `squid_vcom.h`).
- **Thermistor reading**, when a thermistor is fitted. The waveform tables
  are chosen by temperature.

## Bring-up instruments

`examples/scan_bringup` checks the scan signals with the panel power off. It
uses two more peripherals to measure SQUID's own output on the chip:

- **PCNT** (pulse counters) counts the edges of XCL, XLE, XSTL, SPV and CKV
  over a scan, to check the counts per line and per frame.
- **MCPWM capture** (group 1; the scan uses group 0) timestamps XLE and CKV
  edges at 80 MHz, to check where CKV's low pulse sits relative to XLE.

## Interrupts

| Interrupt | Handler | Work |
|---|---|---|
| GDMA EOF mark, once per frame | `on_decision_point` (IRAM) | picks the next list, rewrites one link |
| LCD_CAM frame end, once per frame | `lcd_interrupt_handler` (IRAM) | frame timing statistics, marks finished calls (wakes the task when a slot or frame buffer is free), sets the new frame's link to all-hold until its decision, stream stop |
| Async memcpy done, once per band (optional) | `on_copy_done` | counts a finished copy |

Both scan interrupts are cache-safe: their code is in IRAM and their data in
internal RAM, so they keep running while flash is being written (for example
while a file is saved). The DMA reads frame rows from PSRAM, which on the
ESP32-S31 has its own memory interface, separate from flash. The frame timing
during long flash writes has not been measured yet.
