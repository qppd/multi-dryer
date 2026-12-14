# RH Fallback — Drying Estimates When the Load Cell Fails

The load cell is the primary water-loss sensor. If the HX711 (via Arduino Uno)
stops responding, is disconnected, or gets stuck at `0.00 kg`, the controller
switches to a **Relative-Humidity (RH) based fallback** so drying can continue
safely while the HMI still shows a useful trend.

> **This is an estimate, not a measurement.** The fallback never fabricates a
> weight and never replaces a real reading. The HMI labels every fallback value
> with `~` and the active mode badge reads **RH FALLBACK**. The controller does
> **not** auto-complete a session on estimated data.

Implementation:

- Estimator: `src/MultiDryerController/MultiDryerController/RH_ESTIMATOR.h`
- State machine / triggers / recovery: `.../DRYER_STATE.h`
- Status packet fields: [`../api/espnow-protocol.md`](../api/espnow-protocol.md) §2

---

## 1. When fallback starts

A session enters RH fallback when **either** condition becomes true:

| Condition | Counter / threshold | Typical cause |
|---|---|---|
| Consecutive `0.00 kg` readings | `loadCellZeroStreak >= 5` (`DRYER_ZERO_STREAK_TICKS`) | HX711 unplugged, load cell railed, stuck conversion, Uno link down |
| Load-cell fault | `untrustedTicks >= 5` (`DRYER_SENSOR_FAULT_TICKS`) or an implausible water-loss jump | No conversions, non-finite samples, wild jumps |

A reading counts as "zero" when it is finite and `weight <= 0.01 kg`
(`DRYER_ZERO_EPS_KG`). The fallback is entered at most once per fault episode;
the HMI receives both `FLAG_LOADCELL_FAULT` and `FLAG_RH_FALLBACK`.

If the scale is already unusable at **START** (no samples, or all sampled
readings are `0.00 kg`), the session still starts: `initW = 0`, water loss = 0,
PID/heater/fans run normally, and the RH estimator becomes the active source.
The normal START guards still reject a *non-zero but implausible* initial weight
(under 0.50 kg, over 250 kg, or unstable).

---

## 2. RH estimator method

### 2.1 Absolute humidity (Magnus formula)

Working with raw `%RH` is misleading because the chamber heats up during the
cycle: the same moisture content gives a lower `%RH` at a higher temperature.
The estimator converts every valid SHT31 sample to **absolute humidity** in
g/m³:

```
es = 6.112 * exp(17.62 * T / (243.12 + T))      [hPa]
e  = (RH / 100) * es
AH = 216.7 * e / (273.15 + T)                   [g/m³]
```

`T` is °C and `RH` is 0–100 %. Out-of-range or non-finite samples are rejected
and the last estimates are simply held.

### 2.2 Baseline and moisture release

- During the first **120 s** of a session (`RH_EST_WARMUP_S`) the estimator
  learns the ambient absolute-humidity baseline.
- Afterwards the baseline is frozen for the session.
- Moisture-release proxy:

```
excess = max(0, AH - baseline)          [g/m³]
```

`excess` rises while the product releases water and decays as it approaches
dryness. It is smoothed with a 60 s EWMA to reject sensor noise.

### 2.3 Progress from the falling-rate curve

The estimator tracks the **peak smoothed excess**. Assuming a falling-rate
drying curve, the remaining moisture is proportional to `excess / peak`:

```
raw progress % = 100 * (1 - excess / peak)
```

The raw value is 0 while moisture release is still rising. When the peak has not
yet reached `RH_EST_MIN_PEAK_AH` (0.05 g/m³), progress stays 0 and the status is
`HEATING` (there is no trend to report).

### 2.4 Seamless seed at the moment of failure

At fallback entry the last trustworthy load-cell progress is used as a seed:

```
seed = (waterLossTarget > 0)
         ? waterLoss / waterLossTarget * 100
         : waterLoss                    // nominal 0..100 scale
```

The raw curve is then mapped from its current value onto
`[seed .. 100]`, and the displayed progress is forced to be **monotonic** (it
never jumps backwards). A load cell that fails at 40 % therefore continues from
40 %, not 0 %.

### 2.5 RH water loss

RH water loss is reported on the same scale as the load-cell value:

```
estimated water loss % = progress / 100 * scale
scale = waterLossTarget (if > 0), else 100 %
```

The HMI shows it as `~xx.x%`, in warning yellow, with the mode badge
**RH FALLBACK**. It is never written into the load-cell `waterLoss` field.

### 2.6 RH-based EDT (10-minute refresh)

```
EDT = (100 - progress) / (Δprogress / Δt)
```

- Recalculated **only every 600 000 ms (10 minutes)**.
- Between refreshes the previous EDT is held and re-sent every second.
- If progress moved less than `RH_EST_MIN_EDT_DELTA_PCT` (0.20 %) in the
  interval, the previous EDT is kept.
- The last load-cell EDT is preserved until the first RH EDT exists.
- EDT is clamped to 0 … 7 days. `0` means "unknown / none remaining".

This is the deliberate UI requirement: the estimated EDT must not flicker every
second.

### 2.7 Drying status

| Status | Condition |
|---|---|
| `HEATING` | Warm-up or no measurable peak yet |
| `DRYING` | Progress below 60 % |
| `PLATEAU` | Progress ≥ 60 % |
| `DRY` | Progress ≥ 92 % **and** excess trend is flat (`|d(excess)/dt| ≤ 0.01 g/m³/min`) |

---

## 3. Recovery

The load cell must produce **10 consecutive valid, non-zero, plausible
samples** (`DRYER_RECOVER_TICKS`). Any zero, missing, non-finite, or
`> 250 kg` sample resets the counter.

On recovery:

- `FLAG_LOADCELL_FAULT` and `FLAG_RH_FALLBACK` clear; `calcMode` returns to
  `LOADCELL`.
- If a pre-fault initial weight exists, water loss is **re-anchored to the
  recovered reading** (the normal 5 %/s jump guard is bypassed once).
- If there is no pre-fault initial weight (fallback started before a valid
  START reading), the recovered weight becomes the new initial reference and
  water loss restarts at **0 %**.
- The session is saved to NVS immediately.

---

## 4. Safety behaviour

RH fallback is **monitoring only**:

- Heater, inlet fan, exhaust and the existing SHT31 vent guard run unchanged.
- Manual overrides and PAUSE/STOP/RESUME keep working.
- **Auto-complete is disabled** while `FLAG_RH_FALLBACK` is set: an RH trend is
  not a weight measurement, so the controller never declares a session
  complete from it. `STOP_DRYING` still ends the session normally.
- If the SHT31 itself is invalid, `rhStatus` becomes `UNKNOWN`; the last
  estimates are held and no new values are invented.
- All divisions are guarded (`peak >= 0.05`, `dt > 0`, rate `> 1e-7`,
  `span > 0.01`), so a dead sensor cannot produce NaN/Inf or a divide-by-zero.

---

## 5. Persistence

The NVS session magic was bumped **`0xD3 → 0xD4`** because the saved record now
includes:

| Key | Meaning |
|---|---|
| `rhFb` | Fallback active |
| `rhProg` | RH progress % |
| `rhWl` | RH estimated water loss % |
| `edt` | Last displayed EDT |

A session saved by older firmware is deliberately discarded once after the
update (format changed). A fallback session is restored even when `initW = 0`,
because no load-cell reference is expected in that mode.

---

## 6. HMI indication

| Location | Load-cell mode | RH fallback |
|---|---|---|
| Top bar mode badge | `LOADCELL` (green) | `RH FALLBACK` (yellow) |
| Water-loss card | `xx.x%` | `~xx.x%` (yellow) |
| Water-loss bar | normal colours | yellow estimate |
| EDT | `EDT: 2H 05M` | `EDT~: 2H 05M` |
| Weight card | `xx.x kg` | `FAULT` |
| Diagnostics → Calc Mode | `LOADCELL` | `RH FALLBACK` |
| Diagnostics → Dry Progress | `42% (WEIGHT)` | `~42% (PLATEAU)` |
| Diagnostics → RH Water Loss | `-- (load cell)` | `~42.0% (est)` |
| Diagnostics → Zero Streak | `0 / 5` | current streak, red at 5 |

The dashboard state badge also appends drying progress (e.g. `DRYING 42%`).
The alert popup changes from **SCALE FAULT** to **RH FALLBACK ACTIVE**, which
explains that estimates are in use and auto-complete is disabled.

---

## 7. Worked example

Assume a 10.0 kg load, target water loss 60 %, and the scale fails after a
trustworthy 18 % water loss:

1. Seed progress = `18 / 60 * 100 = 30 %`.
2. Baseline AH learned during warm-up, e.g. 11.5 g/m³.
3. Peak smoothed excess, e.g. 6.0 g/m³.
4. Later, excess = 3.0 g/m³ → raw progress = `100 * (1 - 3/6) = 50 %`.
5. Adjusted progress = `30 + (50 - ref) * (100 - 30) / (100 - ref)` (monotonic).
6. If adjusted progress = 55 %, estimated water loss = `55/100 * 60 = 33 %`
   → HMI shows `~33.0%`.
7. At the next 10-minute mark, if progress moved 4 % in 600 s:
   `EDT = (100 - 55) / (4 / 600) = 6750 s ≈ 1H 52M` → HMI shows `EDT~: 1H 52M`.

---

## 8. Verification

### 8.1 Reference-model tests

`tests/rh_fallback_sim.py` is a dependency-free Python port of the estimator
and transition rules. It uses **synthetic** curves only (not measurements) to
check invariants.

```
python tests/rh_fallback_sim.py
```

Result: **28 passed, 0 failed** (2026-12-08). Covered:

- Magnus absolute-humidity sanity and temperature dependence.
- 4 zero readings do not trigger; the 5th triggers fallback exactly once.
- 9 valid samples do not recover; the 10th recovers and re-anchors water loss.
- Fallback starts at the load-cell seed and RH progress is monotonic.
- Water loss uses the configured target scale; target 0 uses the 100 % nominal
  scale without dividing by zero.
- EDT refreshes at 600 s intervals and is held between refreshes.
- Invalid/NaN RH holds the last values and raises `RH_STATUS_UNKNOWN`.
- Implausible load-cell water-loss jumps (> 5 %/tick) are rejected.

### 8.2 Firmware builds

| Firmware | FQBN | Result |
|---|---|---|
| Controller | `esp32:esp32:esp32` | ✅ 958 237 bytes (73 %), globals 44 760 (13 %) |
| HMI | `esp32:esp32:esp32s3:FlashSize=16M,PartitionScheme=huge_app` | ✅ 1 452 289 bytes (46 %), globals 93 320 (28 %) |
| Load-cell node | `arduino:avr:uno` | ✅ HX711_ADC by Olav Kallhovd required |

Build commands (bundled `arduino-cli`):

```powershell
arduino-cli compile --fqbn esp32:esp32:esp32 `
  "src\MultiDryerController\MultiDryerController"

arduino-cli compile --fqbn "esp32:esp32:esp32s3:FlashSize=16M,PartitionScheme=huge_app" `
  "src\MultiDryerHMI"

arduino-cli compile --fqbn arduino:avr:uno `
  "src\MultiDryerUno\MultiDryerUno"
```

### 8.3 Bench checks still required

- Pull the HX711 data line / Uno link mid-session → verify `RH FALLBACK` appears after
  5 s, water loss/EDT show `~`, heater/fans keep running, and no COMPLETE popup.
- Reconnect the HX711 → verify recovery after ~10 s and normal water loss.
- Start with the HX711 disconnected → verify fallback start and later re-anchor.
- Remove the SHT31 during fallback → verify `UNKNOWN` status and held values.
- Reboot the controller mid-fallback → verify the session and estimates resume.