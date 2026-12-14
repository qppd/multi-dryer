# Multi Dryer — Documentation

Central index of all project documentation.

## Existing Docs

| Doc | Path | Status |
|---|---|---|
| Wiring diagram & schematic | [`schematic/wiring-diagram.md`](schematic/wiring-diagram.md) | ✅ Fritzing schematic current (3-SSR) — Cirkit link stale (old 4-SSR) |
| Hardware wiring plan (written) | [`schematic/hardware-wiring.md`](schematic/hardware-wiring.md) | ✅ complete |
| ESP-NOW protocol / API | [`api/espnow-protocol.md`](api/espnow-protocol.md) | ✅ complete |
| Technology stack | [`stacks/tech-stack.md`](stacks/tech-stack.md) | ✅ complete |
| Bring-up / boot checklist | [`guides/bring-up-checklist.md`](guides/bring-up-checklist.md) | ✅ complete |
| Calibration guide | [`guides/calibration-guide.md`](guides/calibration-guide.md) | ✅ complete |
| Troubleshooting guide | [`guides/troubleshooting.md`](guides/troubleshooting.md) | ✅ complete |
| System architecture | [`system-architecture.md`](system-architecture.md) | ✅ complete |
| Block diagram | [`diagrams/block-diagram.md`](diagrams/block-diagram.md) | ✅ complete |
| Flow charts | [`diagrams/flow-chart.md`](diagrams/flow-chart.md) | ✅ complete |
| Safety & thermal design | [`guides/safety-and-thermal.md`](guides/safety-and-thermal.md) | ✅ complete |
| HMI user guide | [`guides/hmi-user-guide.md`](guides/hmi-user-guide.md) | ✅ complete |
| RH fallback (load-cell failure) | [`guides/rh-fallback.md`](guides/rh-fallback.md) | ✅ complete (reference-model tests in `tests/rh_fallback_sim.py`) |

> Written pin-by-pin plan, planning notes, and reference projects live in
> `references/` (local, git-ignored) — notably
> `references/plans/hardware-wiring.md` and `references/plans/multi-dryer-planning.md`.

## Required Docs — Roadmap

Docs that should exist before / during hardware bring-up, in priority order:

| # | Doc | Why it's required | Status |
|---|---|---|---|
| 1 | **Hardware wiring plan (written)** | Pin-by-pin reference for assembly & debugging | ✅ [`schematic/hardware-wiring.md`](schematic/hardware-wiring.md) |
| 2 | **Bring-up / boot checklist** | Ordered tests (boot, fail-safe, flash, WiFi, load cell, outputs, thermal) | ✅ [`guides/bring-up-checklist.md`](guides/bring-up-checklist.md) |
| 3 | **Calibration guide** | TARE + two-point `CALIBRATE:<kg>` procedure and how the factor/session offset persist in NVS/EEPROM | ✅ [`guides/calibration-guide.md`](guides/calibration-guide.md) |
| 4 | **Architecture overview** | Module diagram & data flow (sensors → PID → state machine → ESP-NOW → HMI) for onboarding | ✅ [`system-architecture.md`](system-architecture.md) + [`diagrams/`](diagrams/) |
| 5 | **HMI user guide** | What each screen does, button semantics (start/pause/resume/stop, presets, manual mode) | ✅ [`guides/hmi-user-guide.md`](guides/hmi-user-guide.md) |
| 6 | **Troubleshooting guide** | MAC pairing, no-status-packet, sensor-fail vent behavior, NVS session resurrection | ✅ [`guides/troubleshooting.md`](guides/troubleshooting.md) |
| 7 | **Safety & thermal design** | SSR strategy, fuses, thermal cutoff, SHT31 vent guard, live-wiring rules | ✅ [`guides/safety-and-thermal.md`](guides/safety-and-thermal.md) |
| 8 | **BOM / procurement** | Parts list with specs & quantities for ordering | ✅ [`guides/bom.md`](guides/bom.md) |
| 9 | **Test plan** | Unit/bench tests for the state machine & protocol helpers, HMI screen checks | ✅ [`guides/test-plan.md`](guides/test-plan.md) |
| 10 | **RH fallback guide** | Load-cell failure detection, RH estimates, recovery, safety and tests | ✅ [`guides/rh-fallback.md`](guides/rh-fallback.md) |

## Conventions

- Keep protocol docs in sync with `espnow_protocol.h` (the header is the source of truth).
- Keep the shared header **byte-identical** in both firmware folders.
- Diagrams go in `docs/diagrams/`, schematics in `docs/schematic/`.
