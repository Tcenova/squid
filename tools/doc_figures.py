"""Draw the SVG figures in docs/figures from docs/figures/figure_data.json.

The data comes from squid's own code (tools/doc_data.c): the timing model,
the scan backend's signal placement and example updates run on the real
engine. This script only draws it.

    cmake --build build
    ./build/doc_data docs/figures/figure_data.json
    python3 tools/doc_figures.py            # needs: pip install -r docs/requirements.txt

SPDX-License-Identifier: MIT
"""

import json
import pathlib

import matplotlib

matplotlib.use("svg")
import matplotlib.pyplot as plt  # noqa: E402  (after choosing the backend)
from matplotlib.colors import ListedColormap  # noqa: E402

FIGURE_DIRECTORY = pathlib.Path(__file__).resolve().parent.parent / "docs" / "figures"

# Text stays text in the SVG (smaller, searchable), and the output is the same
# on every run, so a changed figure shows up as a real diff.
matplotlib.rcParams.update(
    {
        "svg.fonttype": "none",
        "svg.hashsalt": "squid",
        "font.family": "sans-serif",
        "font.size": 10,
        "axes.spines.top": False,
        "axes.spines.right": False,
    }
)
SVG_METADATA = {"Date": None, "Creator": "tools/doc_figures.py"}

COLOR_INK = "#1f2328"
COLOR_MUTED = "#656d76"
COLOR_SIGNAL = "#0969da"
COLOR_DATA = "#ddf4ff"
COLOR_ACCENT = "#cf222e"
COLOR_TOWARD_BLACK = "#24292f"
COLOR_TOWARD_WHITE = "#f2b705"
COLOR_HOLD = "#eaeef2"
COLOR_RENDERED = "#0969da"
COLOR_REPEATED = "#9ecbff"
COLOR_DISCHARGE = "#8c959f"

LEVEL_NAMES = {0: "black", 4: "dark grey", 6: "grey", 15: "white"}


def save(figure, name):
    """Write one figure as SVG and close it."""
    path = FIGURE_DIRECTORY / name
    figure.savefig(path, format="svg", metadata=SVG_METADATA, bbox_inches="tight")
    plt.close(figure)
    print(f"wrote {path.relative_to(FIGURE_DIRECTORY.parent.parent)}")


def step_signal(axis, row, edges_ns, start_level, end_ns, start_ns=0.0, scale=1e-3, dashed=False):
    """Draw a digital signal on row `row` that flips level at each edge time."""
    times = [start_ns]
    levels = [start_level]
    level = start_level
    for edge in sorted(edges_ns):
        if edge < start_ns:
            level ^= 1
            levels[0] = level
            continue
        if edge > end_ns:
            break
        times.append(edge)
        levels.append(level)
        level ^= 1
        times.append(edge)
        levels.append(level)
    times.append(end_ns)
    levels.append(level)
    axis.plot(
        [time * scale for time in times],
        [row + 0.7 * value for value in levels],
        color=COLOR_SIGNAL,
        linewidth=1.5,
        linestyle="--" if dashed else "-",
    )


def span(axis, start, end, height, label, above=True):
    """A labelled double arrow between two x positions."""
    axis.annotate("", xy=(start, height), xytext=(end, height),
                  arrowprops={"arrowstyle": "<->", "color": COLOR_ACCENT, "linewidth": 1.1})
    axis.text((start + end) / 2, height + (0.12 if above else -0.3), label, color=COLOR_ACCENT,
              ha="center", va="bottom", fontsize=9)


def signal_axis(axis, names):
    """Signal names as y tick labels, one row each, top to bottom."""
    axis.set_yticks([index + 0.35 for index in range(len(names))])
    axis.set_yticklabels(list(reversed(names)))
    axis.tick_params(axis="y", length=0)
    axis.spines["left"].set_visible(False)
    axis.set_ylim(-0.4, len(names) + 0.2)


def draw_line_timing(line):
    """The first three lines of a frame, and the start of the SPV line zoomed in."""
    line_ns = line["line_ns"]
    lines_shown = 3
    figure, (overview, zoom) = plt.subplots(2, 1, figsize=(10, 7.4), gridspec_kw={"height_ratios": [1, 1.15]})

    # Overview: rows from the top: SPV, XLE, CKV, XSTL, data.
    names = ["SPV", "XLE", "CKV", "XSTL", "D0..D7"]
    signal_axis(overview, names)
    end_ns = lines_shown * line_ns
    row_of = {name: len(names) - 1 - index for index, name in enumerate(names)}
    starts = [index * line_ns for index in range(lines_shown)]
    step_signal(overview, row_of["SPV"], [0, line_ns], 1, end_ns)
    step_signal(overview, row_of["XLE"], [s + line["latch_start_ns"] for s in starts]
                + [s + line["latch_end_ns"] for s in starts], 0, end_ns)
    step_signal(overview, row_of["CKV"], [s + line["gate_fall_ns"] for s in starts]
                + [s + line["gate_rise_ns"] for s in starts], 1, end_ns)
    data_starts = starts[1:]
    step_signal(overview, row_of["XSTL"], [s + line["data_start_ns"] for s in data_starts]
                + [s + line["data_end_ns"] for s in data_starts], 1, end_ns)
    bus_row = row_of["D0..D7"]
    # The idle bus is a line at mid height, drawn only between the data boxes
    # so that it does not cross their labels.
    idle_from = 0.0
    for start in data_starts:
        left = (start + line["data_start_ns"]) / 1000
        width = (line["data_end_ns"] - line["data_start_ns"]) / 1000
        overview.plot([idle_from, left], [bus_row + 0.35] * 2, color=COLOR_SIGNAL, linewidth=1.5)
        idle_from = left + width
        # Above the grid lines (zorder 1.5), below the text (3).
        overview.add_patch(plt.Rectangle((left, bus_row), width, 0.7, facecolor=COLOR_DATA,
                                         edgecolor=COLOR_SIGNAL, linewidth=1, zorder=2))
        overview.text(left + width / 2, bus_row + 0.35, f"{line['data_clocks']} bytes: one row of drive codes",
                      ha="center", va="center", fontsize=8.5)
    overview.plot([idle_from, end_ns / 1000], [bus_row + 0.35] * 2, color=COLOR_SIGNAL, linewidth=1.5)
    for index in range(lines_shown):
        label = "line 0: SPV low, no data" if index == 0 else f"line {index}: data"
        overview.text((index + 0.5) * line_ns / 1000, -0.35, label, ha="center", color=COLOR_MUTED, fontsize=9)
    span(overview, line["gate_rise_ns"] / 1000, line_ns / 1000, row_of["SPV"] + 0.85,
         f"SPV hold after CKV rises: {(line_ns - line['gate_rise_ns']) / 1000:.1f} µs")
    overview.set_xlim(0, end_ns / 1000)
    overview.set_xlabel("µs")
    overview.set_title(
        f"First lines of a frame: {line['line_clocks']}-clock lines of {line_ns / 1000:.0f} µs at "
        f"{line['pixel_clock_hz'] / 1e6:.0f} MHz", loc="left", fontsize=11)
    overview.grid(axis="x", color="#d0d7de", linestyle=":")

    # Zoom: the first 1.6 µs of line 0, every pixel clock visible.
    zoom_end_ns = 1600.0
    names = ["SPV", "XCL", "XLE", "CKV", "XSTL"]
    signal_axis(zoom, names)
    row_of = {name: len(names) - 1 - index for index, name in enumerate(names)}
    clock_ns = line["clock_ns"]
    clock_edges = []
    time = 0.0
    while time < zoom_end_ns:
        clock_edges += [time, time + clock_ns / 2]
        time += clock_ns
    step_signal(zoom, row_of["SPV"], [0], 1, zoom_end_ns, scale=1)
    step_signal(zoom, row_of["XCL"], clock_edges, 0, zoom_end_ns, scale=1)
    step_signal(zoom, row_of["XLE"], [line["latch_start_ns"], line["latch_end_ns"]], 0, zoom_end_ns, scale=1)
    step_signal(zoom, row_of["CKV"], [line["gate_fall_ns"], line["gate_rise_ns"]], 1, zoom_end_ns, scale=1)
    step_signal(zoom, row_of["XSTL"], [line["data_start_ns"]], 1, zoom_end_ns, scale=1, dashed=True)
    zoom.text(line["data_start_ns"] + 20, row_of["XSTL"] - 0.3, "dashed: data lines only (line 0 has no data)",
              color=COLOR_MUTED, fontsize=8.5)
    span(zoom, 0, line["gate_fall_ns"], 5.0, f"SPV setup {line['gate_fall_ns']:.1f} ns")
    span(zoom, line["latch_end_ns"], line["data_start_ns"], 5.0,
         f"XLE end to data {line['data_start_ns'] - line['latch_end_ns']:.0f} ns")
    span(zoom, line["gate_fall_ns"], line["gate_rise_ns"], row_of["CKV"] + 0.22,
         f"CKV low {line['gate_rise_ns'] - line['gate_fall_ns']:.0f} ns: no row is on while XLE switches")
    zoom.set_xlim(0, zoom_end_ns)
    zoom.set_ylim(-0.6, 5.6)
    zoom.set_xlabel("ns")
    zoom.set_title(f"Start of line 0, zoomed in: XLE {line['latch_offset_clocks']} clocks into the line, "
                   "CKV from a timer restarted by XLE", loc="left", fontsize=11)
    zoom.grid(axis="x", color="#d0d7de", linestyle=":")
    figure.tight_layout(h_pad=2.5)
    save(figure, "line_timing.svg")


def draw_frame_layout(frame):
    """The lines of one frame, the two kinds of DMA list, and the decision point."""
    line_ms = frame["frame_us"] / frame["frame_lines"] / 1000
    figure, axis = plt.subplots(figsize=(10, 3.6))
    rows = {"lines": 2.0, "slot": 1.0, "hold": 0.0}
    height = 0.6

    lead = frame["lead_hold_lines"]
    panel_rows = frame["height"]
    trailing = frame["trailing_hold_lines"]
    segments = [
        (0, 1, COLOR_ACCENT),
        (1, lead, "#8c959f"),
        (1 + lead, panel_rows, COLOR_DATA),
        (1 + lead + panel_rows, trailing, "#8c959f"),
        (1 + frame["dma_lines"], 1, COLOR_ACCENT),
    ]
    for first, count, color in segments:
        axis.broken_barh([(first * line_ms, count * line_ms)], (rows["lines"], height),
                         facecolors=color, edgecolors=COLOR_INK, linewidth=0.6)
    axis.text((1 + lead + panel_rows / 2) * line_ms, rows["lines"] + height / 2,
              f"{panel_rows} panel rows (lines {1 + lead}..{lead + panel_rows})", ha="center", va="center")
    axis.text(0, rows["lines"] + height + 0.12,
              f"line 0: SPV; lines 1..{lead}: all-hold lead-in", fontsize=8.5, color=COLOR_MUTED)
    axis.text(frame["frame_lines"] * line_ms, rows["lines"] + height + 0.12,
              f"{trailing} all-hold lines, then a line without data", fontsize=8.5, color=COLOR_MUTED, ha="right")

    dma_lines = frame["dma_lines"]
    axis.broken_barh([(line_ms, dma_lines * line_ms)], (rows["slot"], height), facecolors="white",
                     edgecolors=COLOR_INK, linewidth=0.6)
    # One item per line is too fine to draw: a mark every 8 items shows the grain.
    for item in range(8, dma_lines, 8):
        axis.plot([(1 + item) * line_ms] * 2, [rows["slot"], rows["slot"] + height], color="#d0d7de",
                  linewidth=0.4)
    axis.text((1 + dma_lines / 2) * line_ms, rows["slot"] + height / 2,
              f"{dma_lines} items, one per line, each pointing at a {frame['row_bytes']}-byte row",
              ha="center", va="center", bbox={"facecolor": "white", "edgecolor": "none", "pad": 1})

    block_rows = frame["hold_block_rows"]
    blocks = []
    colors = []
    for block in range(frame["hold_blocks"]):
        first_item = block * block_rows
        count = min(block_rows, dma_lines - first_item)
        blocks.append(((1 + first_item) * line_ms, count * line_ms))
        colors.append("#ffebe9" if block == frame["hold_decision_block"] else "#f6f8fa")
    axis.broken_barh(blocks, (rows["hold"], height), facecolors=colors, edgecolors=COLOR_MUTED, linewidth=0.5)
    axis.text((1 + dma_lines / 2) * line_ms, rows["hold"] + height / 2,
              f"{frame['hold_blocks']} items, each reading {block_rows} zero rows from one shared block",
              ha="center", va="center", bbox={"facecolor": "white", "edgecolor": "none", "pad": 1})

    decision_ms = (1 + frame["decision_item"] + 1) * line_ms
    frame_ms = frame["frame_lines"] * line_ms
    axis.axvline(decision_ms, ymin=0.06, ymax=0.78, color=COLOR_ACCENT, linewidth=1.5)
    span(axis, decision_ms, frame_ms, -0.45, f"{frame_ms - decision_ms:.1f} ms")
    axis.text(decision_ms - 0.1, -0.52,
              f"decision point: EOF mark on item {frame['decision_item']} ({frame['decision_percent']} % of the rows), then this long to choose what follows",
              color=COLOR_ACCENT, ha="right", va="top", fontsize=9)

    axis.set_yticks([rows["lines"] + height / 2, rows["slot"] + height / 2, rows["hold"] + height / 2])
    axis.set_yticklabels(["LCD_CAM lines", "slot list\n(frame data)", "all-hold list\n(filler frame)"])
    axis.tick_params(axis="y", length=0)
    axis.spines["left"].set_visible(False)
    axis.set_xlim(0, frame_ms)
    axis.set_ylim(-0.7, 3.0)
    axis.set_xlabel("ms")
    axis.set_title(f"One frame: {frame['frame_lines']} lines of {line_ms * 1000:.0f} µs = {frame_ms:.3f} ms "
                   f"({frame['frame_rate_millihertz'] / 1000:.2f} Hz)", loc="left", fontsize=11)
    save(figure, "frame_layout.svg")


def transition_label(from_level, to_level):
    """'white to black (15 → 0)', or 'unchanged white (15 → 15)'."""
    if from_level == to_level:
        return f"unchanged {LEVEL_NAMES.get(from_level, from_level)} ({from_level} → {to_level})"
    return (f"{LEVEL_NAMES.get(from_level, from_level)} to {LEVEL_NAMES.get(to_level, to_level)} "
            f"({from_level} → {to_level})")


def draw_update(update, title, frame_ms):
    """One update, frame by frame: the drive code each pixel change gets."""
    codes = update["codes"]  # [frame][transition]
    frame_count = len(codes)
    transitions = update["transitions"]
    figure, (strip, grid) = plt.subplots(
        2, 1, figsize=(max(7.5, 2.6 + 0.2 * frame_count), 1.6 + 0.28 * len(transitions)),
        gridspec_kw={"height_ratios": [0.6, len(transitions)]}, sharex=True)

    # Which frames the CPU rendered, which the DMA scanned again, and the
    # discharge frames at the end (all rows point at the shared zero row).
    first_discharge = frame_count - update["discharge_frames"]
    for frame, rendered in enumerate(update["rendered"]):
        if frame >= first_discharge:
            color = COLOR_DISCHARGE
        else:
            color = COLOR_RENDERED if rendered else COLOR_REPEATED
        tall = rendered or frame >= first_discharge
        strip.add_patch(plt.Rectangle((frame + 0.08, 0.05 if tall else 0.35), 0.84, 0.9 if tall else 0.3,
                                      facecolor=color, edgecolor="none"))
    strip.set_ylim(0, 1)
    strip.set_yticks([0.5])
    strip.set_yticklabels(["rendered / repeated"])
    strip.tick_params(axis="both", length=0)
    for side in ("left", "bottom"):
        strip.spines[side].set_visible(False)

    color_map = ListedColormap([COLOR_HOLD, COLOR_TOWARD_BLACK, COLOR_TOWARD_WHITE, COLOR_HOLD])
    grid.pcolormesh([[code for code in column] for column in zip(*codes)], cmap=color_map, vmin=0, vmax=3,
                    edgecolors="white", linewidth=0.8)
    grid.set_ylim(len(transitions), 0)
    grid.set_yticks([index + 0.5 for index in range(len(transitions))])
    grid.set_yticklabels([transition_label(*pair) for pair in transitions])
    grid.tick_params(axis="y", length=0)
    grid.spines["left"].set_visible(False)
    grid.set_xlim(0, frame_count)
    grid.set_xticks(range(0, frame_count + 1, 5))
    grid.set_xlabel("frame")

    legend = [
        plt.Rectangle((0, 0), 1, 1, facecolor=COLOR_TOWARD_BLACK),
        plt.Rectangle((0, 0), 1, 1, facecolor=COLOR_TOWARD_WHITE),
        plt.Rectangle((0, 0), 1, 1, facecolor=COLOR_HOLD, edgecolor=COLOR_MUTED),
        plt.Rectangle((0, 0), 1, 1, facecolor=COLOR_RENDERED),
        plt.Rectangle((0, 0), 1, 1, facecolor=COLOR_REPEATED),
        plt.Rectangle((0, 0), 1, 1, facecolor=COLOR_DISCHARGE),
    ]
    # About 0.5 inch below the grid, whatever its height (0.28 inch per row).
    legend_offset = -0.5 / (0.28 * len(transitions))
    grid.legend(legend, ["push toward black", "push toward white", "hold (0 V)", "frame rendered by the CPU",
                         "same frame scanned again", "discharge frame (nothing to render)"],
                loc="upper left", bbox_to_anchor=(0, legend_offset), ncol=3, frameon=False, fontsize=9)
    strip.set_title(f"{title}\n{update['frames_scanned']} frames scanned ({update['frames_scanned'] * frame_ms:.0f} ms "
                    f"at {frame_ms:.2f} ms per frame), {update['frames_rendered']} rendered by the CPU, "
                    "then the discharge frame", loc="left", fontsize=10)
    save(figure, f"{update['name']}.svg")


def main():
    data = json.loads((FIGURE_DIRECTORY / "figure_data.json").read_text())
    draw_line_timing(data["line"])
    draw_frame_layout(data["frame"])
    frame_ms = data["frame"]["frame_us"] / 1000
    titles = {
        "update_gc16": "Text page to text page, an example GC16 table ({phases} phases) as written",
        "update_gc16_at_once": "The same, with SQUID_UPDATE_START_ALL_TRANSITIONS_AT_ONCE",
        "update_du": "DU: black and white only, an example table ({phases} phases)",
    }
    for update in data["updates"]:
        draw_update(update, titles[update["name"]].format(phases=update["table_phases"]), frame_ms)


if __name__ == "__main__":
    main()
