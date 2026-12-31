# How SQUID works

SQUID drives a raw-parallel e-paper panel (one without its own controller)
from an ESP32-S31. It turns "show this 4-bit image" into a stream of frames
of drive codes and scans them into the panel at a fixed frame rate.

SQUID has two goals:

- **exact frame timing**, because the waveforms assume it;
- **little CPU work**, because the CPU should be free for the application
  while the panel updates.

This page explains the parts and how they work together.
[Hardware accelerators](hardware.md) explains the peripherals in detail.

SQUID is not tied to one panel, board or waveform: the panel timing, the
board's power control and the waveform tables are all inputs. Where this page
gives numbers, they are examples from the panel SQUID was tested with:
1216 x 684 pixels, a 20 MHz pixel clock and 85 Hz frames.

## Background: what a raw-parallel panel needs

An e-paper pixel moves only while a voltage is on it. The panel has no memory
for the image. The driver writes every row again in every frame, and each
pixel gets one of three **drive codes** per frame:

| Code | Meaning |
|---|---|
| 0, hold | no voltage: the pixel stays where it is |
| 1, toward black | one push toward black |
| 2, toward white | one push toward white |

A **waveform** says which code a pixel gets in each frame (each **phase**),
for every pair of (current grey level, target grey level). An update from
one image to the next plays the waveform from its first phase to its last,
one frame per phase. A 16-grey update (GC16) usually takes a few dozen
frames; the example table in the figures below has 36 phases.

The panel has two kinds of driver chip along its edges:

- **source drivers** take one row of codes over an 8-bit bus (four pixels
  per byte, clocked by XCL) and put them on the column lines when XLE
  latches them;
- **gate drivers** switch on one row at a time. SPV starts a frame and each
  CKV pulse moves to the next row.

A pixel keeps the voltage of the last frame written to it. That has two
consequences:

1. **Frames must come at a steady rate.** A late frame drives every pixel
   longer, and the grey levels come out wrong.
2. **An update must end with a frame of holds** (the discharge frame).
   Otherwise the last push keeps acting after the update.

## The parts

```mermaid
flowchart LR
    app["Application<br/>(or display.c)"]
    subgraph core["Portable core (src/core)"]
        engine["Update engine<br/>engine.c"]
        planner["Frame planner<br/>plan.c"]
        kernels["Row kernels<br/>render_fast.c, simd.c,<br/>arch/"]
        waveform["Waveform tables<br/>waveform.c + third_party"]
        timing["Timing model<br/>timing.c, panel presets"]
    end
    subgraph esp32["ESP32 hardware (src/esp32)"]
        scan["Scan backend<br/>scan_lcd.c, scan_feed_*.c"]
        copier["Row copier (optional)<br/>dma_copier.c"]
    end
    board["Board: power and outputs<br/>board file, src/power"]
    sim["Simulator (host)<br/>src/sim"]
    panel[("Panel")]

    app -->|"target image, mode"| engine
    app -->|"power on/off,<br/>output enable"| board
    engine --> planner
    engine --> kernels
    engine --> waveform
    engine -->|"frames of row pointers<br/>(frame sink)"| scan
    engine -.->|"or, on a PC"| sim
    engine -.-> copier
    timing --> scan
    scan -->|"XCL, XLE, XSTL, SPV, CKV, D0..D7"| panel
    board -->|"high-voltage rails, VCOM,<br/>XOE, MODE"| panel
```

- The **engine** knows nothing about hardware. It hands each rendered frame
  to a **frame sink**. On the device that sink is the scan backend; on a PC
  it is the simulator, which is how the host tests check the engine.
- The **scan backend** knows nothing about images. It receives a table with
  one pointer per panel row and scans that frame a given number of times.
- The **board** owns panel power and the output-enable lines. The scan
  backend never touches them. The display object switches power on before an
  update and off after it, or the application does when it uses the parts
  directly (see `squid_power.h`).

## One update

`squid_engine_update()` runs three passes and then updates the glass state:
the 4-bit image the engine believes the panel shows.

```mermaid
flowchart TD
    request["Update request<br/>target image, waveform, mode, temperature, flags"]
    analysis["1. Analysis<br/>per row: which pixels change,<br/>and which transitions occur"]
    plan["2. Plan<br/>merge phases that drive alike into runs,<br/>drop idle phases at the start"]
    render["3. Render and scan<br/>per run: render one frame,<br/>queue it with a repeat count"]
    discharge["Discharge frame<br/>(all holds)"]
    commit["Glass state = target<br/>(inside the area)"]
    request --> analysis --> plan --> render
    render -->|"next run"| render
    render --> discharge --> commit
```

### 1. Analysis

The engine compares the target image with the glass state, row by row.

- For each row it finds the **span** of 8-pixel groups that change. Rows
  with no change are **clean**: they are never rendered.
- It collects the set of **transitions** present: a transition is a
  (target level, current level) pair, 256 possible. The planner only looks
  at table entries that some pixel uses.
- With the **transition buffer** (`use_transition_buffer`), it also writes
  one byte per pixel, `(target << 4) | current`. Each frame then only has to
  look codes up. A vector kernel builds these bytes, 32 pixels per step (see
  [the vector unit](hardware.md#pie-vector-unit)).

By default an update is **differential**: unchanged pixels get hold codes.
`SQUID_UPDATE_DRIVE_ALL_PIXELS` drives every pixel in the area, for a full
refresh that clears ghosting.

### 2. Planning

A waveform with N phases would mean N rendered frames, but consecutive
phases often drive the transitions present the same way. The planner merges
them into **runs**: the frame is rendered once and scanned `frame_count`
times. A repeat costs the CPU nothing, because the DMA simply reads the same
frame again.

The planner also drops phases at the start that drive none of the present
transitions. It keeps idle phases in the middle and at the end: a trailing
hold phase is what takes the drive off the pixels.

`SQUID_UPDATE_START_ALL_TRANSITIONS_AT_ONCE` moves every transition's
sequence to start in the first frame, instead of where the table puts it.
Tables line transitions up to finish together, so a short transition
normally waits through idle phases first. Each pixel still gets exactly its
table's sequence; only the idle phases before its first push go away, so
the drive each pixel gets, and its DC balance, is unchanged.

Every frame takes the panel's one frame period. Tables that give each phase
its own time (`phase_times`) are refused with `SQUID_ERR_ARG` rather than
scanned with their times dropped.

### 3. Rendering and scanning

For each run the engine renders one frame and gives it to the sink with the
run's repeat count. Per frame, a row is rendered only if it is dirty **and**
one of its transitions is driven in this phase. Every other row points at one
shared row of zeros. On a page of text most rows are skipped in most frames.

The engine renders ahead into up to four frame buffers (three is a good
choice with a queueing sink).
While the hardware scans one frame, the CPU renders the next. When all
buffers are waiting to be scanned, the engine blocks on the scan backend's
semaphore and the CPU core is free for other tasks.

After the last run, the engine queues one **discharge frame** of holds (all
rows point at the zero row, so it needs no buffer). It then ends the stream
and copies the target into the glass state.

### What an update looks like

The figures below come from the real engine, run on a PC with example
waveform tables (see [Regenerating the figures](#regenerating-the-figures)).
The example is a page of anti-aliased text replaced by another: every change
between black, two greys and white. Each row of the grid is one kind of pixel
change; each column is one scanned frame. The strip on top shows which frames
the CPU rendered (dark blue), which are repeats of the frame before (light
blue, scanned again by the DMA at no CPU cost), and the discharge frame
(grey).

A GC16 table as written, differential:

![Text page to text page, GC16 as written](figures/update_gc16.svg)

The same update with `SQUID_UPDATE_START_ALL_TRANSITIONS_AT_ONCE`:

![Text page to text page, GC16 started at once](figures/update_gc16_at_once.svg)

With these twelve changes both versions take the same number of frames,
because the longest sequence decides the length. Starting everything at once
moves the pushes to black and to white to the start of the update, where
they are visible sooner. It costs more rendered frames, because fewer
neighbouring phases drive alike.

A DU table drives black and white only. An update that asks DU for a gray
target is refused before anything is scanned (`SQUID_ERR_NOT_FOUND`), as is
one that needs a level change its table never drives: scanning it would leave
the glass state wrong. Its phases render into two frames:
one pushing frame, repeated, and one for the trailing hold phases:

![DU update](figures/update_du.svg)

## Scanning: a stream of frames

The scan backend receives frames with `squid_scan_queue_frame()` and scans
them as a **stream**: one frame directly after the other, with no gap, so the
frame period stays exact for the whole update (11,764 µs in the example).

The backend has three **queue slots**, each with its own DMA list. Queueing a
frame writes the row addresses into a free slot's list and writes the rows
back from the CPU cache (see [Memory](#memory)). That is the only per-frame
CPU work in the backend; it reads and writes no pixel data itself.

90 % of the way through every frame, a DMA interrupt (the
**decision point**) chooses what the DMA reads after the current frame. It
does this by rewriting the link at the end of the current list:

```mermaid
stateDiagram-v2
    [*] --> Stopped
    Stopped --> PlayingFrame: queue full, or the task waits<br/>(wait_until_pending, finish)
    PlayingFrame --> PlayingFrame: decision point:<br/>repeats left, or next frame queued
    PlayingFrame --> PlayingFiller: decision point:<br/>nothing queued in time (late_frames + 1)
    PlayingFiller --> PlayingFrame: decision point:<br/>next frame queued
    PlayingFiller --> PlayingFiller: decision point:<br/>still nothing queued
    PlayingFrame --> Stopping: decision point:<br/>nothing queued and finish() called
    PlayingFiller --> Stopping: decision point:<br/>finish() called
    Stopping --> Stopped: frame-end interrupt:<br/>CKV disconnected, task woken
    PlayingFrame --> Stopped: timeout (abort)
    PlayingFiller --> Stopped: timeout (abort)
```

A call counts as scanned at the **frame-end interrupt** of its last frame,
which wakes a task waiting for a slot or a frame buffer. The same interrupt
sets the last link of the frame now starting to the all-hold list, until that
frame's decision point chooses: if a decision point were ever missed, the DMA
would play a 0 V frame, never an extra drive frame.

The ESP32-S3 has no list per slot. An interrupt copies the rows through a ring of
blocks in internal RAM, and its decision point is the moment it has filled in the last
line of a frame, 32 to 48 lines before the panel gets there. The states above are the
same, but there is no link to a hold frame to fall back on: while that interrupt is
held up, the panel gets old lines again.
[Hardware accelerators](hardware.md#the-esp32-s3s-feed-the-bounce-ring) explains it.

If the next frame is not queued in time, the stream plays a **filler**
frame of holds instead of pausing. A filler frame delays the update by one
frame, but it keeps the frame period exact: no pixel is driven for longer
than one frame. `squid_scan_stats_t.late_frames` counts fillers.

The stream starts as late as possible: when all three slots are full, or when
the task first waits. That way it begins with as many frames ready as there
are.

```mermaid
sequenceDiagram
    participant Task as Engine (task)
    participant Scan as Scan backend
    participant DMA as GDMA + LCD_CAM
    participant ISR as Interrupts
    Task->>Scan: queue frame 1 (render, then row pointers)
    Task->>Scan: queue frame 2
    Task->>Scan: queue frame 3 (slots full: stream starts)
    Scan->>DMA: start on slot 1's list
    Task->>Scan: queue frame 4: waits for a free slot
    Note over Task: blocked on a semaphore,<br/>the core is free
    DMA->>ISR: decision point in frame 1 (90 %)
    ISR->>DMA: frame 1 has repeats left: link to slot 1 again
    DMA->>ISR: decision point in the repeat
    ISR->>DMA: link to slot 2
    DMA->>ISR: frame end
    ISR-->>Task: frame 1 scanned: its slot is free
    Task->>Scan: frame 4 into slot 1
    Note over Task,ISR: ... until the discharge frame ...
    Task->>Scan: finish()
    DMA->>ISR: decision point in the last frame
    ISR->>DMA: stop after this frame
    DMA->>ISR: frame end
    ISR-->>Task: stream stopped
```

### Lines and frames

The panel timing (`squid_panel_timing_t`) is given in datasheet terms: pixel
clock, XLE width, porches, lead-in and trailing lines, and limits.
`squid_timing_derive()` turns it into the line and frame the hardware runs,
and checks every limit it knows. A frame is made of:

- line 0, which carries SPV;
- all-hold lead-in lines, so that row 0 reaches the gate driver's first row
  on the CKV pulse the gate driver needs (the 5th for the example panel,
  taken from the datasheet of a related panel and confirmed on hardware);
- one line per panel row;
- trailing lines, the last without data. Its XLE latches the last row.

In the example, a line is 340 pixel clocks of 50 ns (17 µs), and a frame is
692 lines:

![Lines of one frame and the DMA lists](figures/frame_layout.svg)

Within a line, LCD_CAM produces XLE (as HSYNC), XSTL (as DE), the data
bytes and XCL (the pixel clock). SPV is its VSYNC. CKV comes from an MCPWM
timer that every XLE restarts, so CKV can never drift from the lines. CKV is
low while XLE switches the source outputs, so no row is switched on while
its column voltages change:

![Line timing](figures/line_timing.svg)

The backend checks the SPV setup and hold times against the panel's limits
(`min_gate_start_setup_ns` and `min_gate_start_hold_ns`) when it starts.

## Power and safety

Panel power is a set of functions (`squid_power_ops_t`): bring the panel's
high-voltage rails and VCOM up, take them down, enable the outputs, and check
for power faults. The display object (`squid_display.h`) calls them around each
update, and can hold the rails with VCOM off in between:

```mermaid
stateDiagram-v2
    [*] --> Off: board created<br/>(power switched off first)
    Off --> RailsUp: power_on()<br/>rails and VCOM up, outputs still disabled
    RailsUp --> Driving: set_output_enable(true)
    Driving --> RailsUp: set_output_enable(false)
    RailsUp --> Held: set_vcom_enabled(false)<br/>rails up, VCOM and outputs off
    Held --> RailsUp: set_vcom_enabled(true)
    Held --> Off: power_off()
    RailsUp --> Off: power_off()
    Driving --> Off: power_off() disables the outputs first,<br/>or check_power() finds a fault
    Off --> Off: power_on() failed<br/>(the board powers off again)
```

SQUID includes support for the TPS65185, a common e-paper power chip
(`squid_tps65185_power.h`): power-up sequencing, fault checks, VCOM, its
thermistor input and its VCOM kick-back measurement. The sequence belongs to
the chip, so SQUID has it; how the chip is reached belongs to the board, which
gives a few functions for it. The display knows neither: the board's
`create_power` picks the chip driver, or provides the whole set itself. See
[Adding a board](adding-a-board.md).

Some rules every board should follow:

- **A panel must not sit powered without being scanned**: that leaves a DC
  voltage on the ink. A board should switch the power off when it is
  created, in case a crash left it on, and switch it off by itself if it
  stays on too long. The TPS65185 driver does both. Its limit is 10 s by
  default; a display sets it to its hold time plus 30 s.
- **Check for faults after every update.** A power fault during an update
  means the panel was driven wrongly, so every pixel must be driven again (the
  display object does this).

**VCOM** is set per panel at the factory and must be driven close to that
value, within the tolerance the panel's datasheet gives. When a board cannot
read it, SQUID can measure it with the power chip's kick-back measurement:
`squid_vcom.h` explains the method.

## Memory

| Buffer | Size | Example (1216 x 684) | Where |
|---|---|---|---|
| Glass state | width x height / 2 | 416 KB | PSRAM, may be caller-provided |
| Frame buffers | count x width x height / 4 | 624 KB for 3 | PSRAM, may be caller-provided |
| Transition buffer (optional) | width x height | 832 KB | PSRAM, may be caller-provided |
| DMA lists, zero rows, row table, per-row analysis | grows with the row count | about 72 KB | internal RAM |
| Tables of `squid_metalio_waveforms.h`, if used | fixed | about 9 KB | internal RAM |

On the ESP32-S31 the DMA reads frame rows directly from PSRAM. Before a frame is
queued, the backend writes its rows back from the CPU cache (`esp_cache_msync`). On
the ESP32-S3 an interrupt reads them through the cache.

## Where the time goes

An example: a page turn in an e-reader application on the test panel, from
its driver's log (December 2026, before VCOM was switched off during the hold). 441 ms in all, for 32 scanned frames (32 x 11.76 ms =
376 ms) of which 15 were rendered. The steps below, as logged, cover 438 ms
of it.

| Step | Time |
|---|---|
| Power on (the rails were still up from the last update) | 1 ms |
| Until the first frame is queued: analysis 26 ms, planning under 1 ms, first render 6 ms | 39 ms |
| Rendering and queueing the frames, while the stream runs | 329 ms |
| `finish()`: the last queued frames are scanned | 61 ms |
| Commit to the glass state | 8 ms |

Rendering took 3.4 ms per frame on average (7.2 ms at most). The task spent
271 ms of the update blocked, waiting for a free slot. During that time the
core runs other tasks or idles.

## Regenerating the figures

The figures in `docs/figures/` are made in two steps:

1. `tools/doc_data.c`, built with the library, runs SQUID's own timing model
   and engine on the example panel and tables, and writes
   `docs/figures/figure_data.json`.
2. `tools/doc_figures.py` draws the SVG files from that data with
   matplotlib.

```sh
cmake --build build
./build/doc_data docs/figures/figure_data.json
pip install -r docs/requirements.txt
python3 tools/doc_figures.py
```

The CI regenerates the figures and fails if they differ from the committed
ones. Regenerate them after changing the timing model, the planner or the
engine. The scan backend's placement of XLE and CKV is ESP-only code, so
`doc_data.c` holds a copy of its constants: change both together.
