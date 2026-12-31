# Changelog

Versions follow [Semantic Versioning](https://semver.org). Before 1.0, a minor
version may change the API; this file says what to edit.

## 0.1.0 - not released yet

First release.

- Portable core: waveform table access, frame planner, update engine, panel
  timing model with checks against the panel's limits, and render kernels in
  plain C and in ESP32-S31 and ESP32-S3 vector instructions.
- ESP32-S31 scan backend: LCD_CAM, GDMA and MCPWM generate every panel signal
  without the CPU. Queued frames play back to back at a fixed period.
- ESP32-S3 scan backend: the same signals, with the rows copied through a ring in
  internal RAM by an interrupt. Updates go on during flash writes.
- TPS65185 power chip: power-up and power-down order, fault check, a limit on
  how long the panel stays powered, VCOM off between updates, and VCOM
  calibration.
- One display object from one constant board description (`squid_display.h`),
  which handles power, buffers, temperature and recovery after failures.
- PC simulator, unit tests, benchmarks, and examples for the board SQUID is
  tested on.

See "Known limits" in the [README](README.md#known-limits).
