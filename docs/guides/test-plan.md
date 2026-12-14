# Test Plan — Multi Dryer

Verification strategy for the firmware: **host-side unit tests** for pure logic
(protocol + state machine), **command-handler tests** for the ESP-NOW edge cases,
**UART2 link tests** for the Arduino Uno load-cell node, and **HMI screen checks**.
Hardware bring-up is covered separately by
[`bring-up-checklist.md`](bring-up-checklist.md) — this plan is the software layer
that runs *before and alongside* it.

> **Current state:** a dependency-free Python reference model is included at
> [`../../tests/rh_fallback_sim.py`](../../tests/rh_fallback_sim.py) — it covers
> the RH estimator math and fallback transitions with synthetic curves. It is
> **not** a firmware execution harness. A native C++ host harness (with `Serial`,
> `millis()`, `Preferences`, and scale stubs) is still the spec for the rest of
> this plan, using the same technique as the headless screenshot renderer in
> `sim/`. Run the Python model after every change to `RH_ESTIMATOR.h` /
> `DRYER_STATE.h`, and build both firmware targets after any protocol change.

---

## 1. Test Levels

| Level | What | Where | When |
|---|---|---|---|
| **Unit (host)** | Protocol structs/checksum, state machine transitions & math | Native build with stubs (`Serial`, `millis()`, `Preferences`, `scale`) | Every commit touching the shared header or state machine |
| **Command handler (host)** | `handleCmd` gating, ring buffer, arbitration | Same harness, fake `getDryerState()`/`startPID()` | Same |
| **UART2 link (host)** | Line parser, blocking waits, timeout recovery | Same harness, fake `Serial2` + Uno simulator | Every change to `LOADCELL_CONFIG.h` |
| **HMI screen (visual)** | Every screen renders, navigation works, preset manager CRUD | Headless renderer (local `sim/`) + on-device | After any UI change; on-device at bring-up |
| **Hardware (bench)** | Boot, fail-safe, sensors, outputs, PID, thermal | Real rig | [`bring-up-checklist.md`](bring-up-checklist.md) |

---

## 2. Unit Tests — Protocol (`espnow_protocol.h`)

Both halves include this header — it must stay **byte-identical** (the copies drift
at your peril: struct sizes mismatch and every packet is rejected).

| ID | Test | Procedure | Expected |
|---|---|---|---|
| P1 | Struct sizes | `sizeof(EspNowStatusPacket)` / `sizeof(EspNowCmdPacket)` | **46** / **7** (packed, no padding) |
| P2 | Checksum vector | XOR a known byte array, compare to hand-computed value | Matches |
| P3 | Valid status packet | Fill all fields, set `checksum = espnowStatusChecksum()`, call `espnowStatusValid()` | `true` |
| P4 | Corrupted payload | Flip one byte mid-packet (not checksum), recompute nothing | `false` |
| P5 | Corrupted checksum | Flip only the checksum byte | `false` |
| P6 | Wrong type | Set `packetType` ≠ `ESPNOW_PKT_STATUS` with a valid checksum | `false` (type gate) |
| P7 | Cmd packet validity | Same as P3–P6 for `EspNowCmdPacket` / `espnowCmdValid()` | Per case |
| P8 | Header sync | `diff` the two `espnow_protocol.h` copies (controller vs HMI) | Identical |

---

## 3. Unit Tests — State Machine (`DRYER_STATE.h`)

Host harness with stubs: `millis()` returns a scripted clock, `readLoadCell()`/
`updateLoadCell()` return a scripted weight, `Preferences` backed by a RAM map,
`Serial` a no-op logger. Drive `updateDrying()` at 1 Hz by advancing the clock.

### 3.1 Transitions

| ID | Test | Procedure | Expected |
|---|---|---|---|
| S1 | IDLE → DRYING | `startDrying()` from IDLE | State `DRYING`, initial weight captured, PID started |
| S2 | Start while already DRYING | `startDrying()` twice | Second call is a no-op (stays DRYING) |
| S3 | DRYING → PAUSED | `pauseDrying()` | State `PAUSED`, PID stopped (all SSRs off) |
| S4 | PAUSED → DRYING | `resumeDrying()` | State `DRYING`, PID restarted |
| S5 | Resume when not PAUSED | `resumeDrying()` from IDLE | No-op |
| S6 | DRYING → COMPLETE | Drive weight to the water-loss target | Auto-completes: state `COMPLETE`, PID stopped |
| S7 | Any → IDLE | `stopDrying()` | State `IDLE`, session cleared, PID stopped |
| S8 | Restart from PAUSED | `startDrying()` while PAUSED | Fresh session (new initial weight, runtime reset) |

### 3.2 Water-loss math

| ID | Test | Procedure | Expected |
|---|---|---|---|
| W1 | Basic math | initW = 10.0 kg, weight = 8.0 kg | Water loss **20.0 %** |
| W2 | Negative clamp | weight > initW (gained weight / tare drift) | Clamped to **0.0 %** |
| W3 | Upper clamp | weight → 0 | Clamped to **100.0 %** |
| W4 | No usable init | initW ≤ 0.01 kg | Water loss stays **0.0 %** |
| W5 | Fresh-session reset | Stop → start with new weight | initW re-captured, loss resets to 0 |

### 3.3 Runtime & EDT

| ID | Test | Procedure | Expected |
|---|---|---|---|
| R1 | Accumulation | Advance 10 s in DRYING | `runtimeSeconds == 10` |
| R2 | Pause freezes | Pause, advance 30 s, resume | Runtime continues from 10 s (no pause drift) |
| R3 | EDT estimate | loss 10 % at 100 s, target 40 % | EDT ≈ (40−10)/(10/100) = **300 s** |
| R4 | EDT unknown rate | loss 0 % (rate < 0.0001 %/s) | EDT = **0** (unknown) |
| R5 | EDT after complete | Auto-complete reached | EDT = **0** |

### 3.4 NVS persistence & restore

| ID | Test | Procedure | Expected |
|---|---|---|---|
| N1 | No magic | Fresh namespace (magic absent) | No restore; state IDLE |
| N2 | Config-only restore | Saved marker IDLE + setpt/wlTgt | Setpoint & target restored, no session |
| N3 | Resume DRYING | Marker DRYING + initW/runMs/hxoff | State `DRYING`, runtime restored, HX711 offset re-applied, PID restarted |
| N4 | Resume PAUSED | Marker PAUSED | State `PAUSED`, PID **not** restarted |
| N5 | Config persist scope | `persistDryerConfig()` then inspect keys | Writes only `magic`/`wlTgt`/`setpt` — **never** `state`/`initW`/`runMs`/`hxoff` |
| N6 | Complete clears session | Auto-complete then inspect marker | `state` marker = IDLE (no resurrection on next boot) |
| N7 | Save cadence | Drying > 30 s, `_lastSaveMs` throttle | Session re-saved every ~30 s, not every tick |
| N8 | Fallback save/restore | Save mid-fallback, reboot | `rhFb`/`rhProg`/`rhWl`/`edt` restored; `calcMode = RH_FALLBACK`; no load-cell reference required |
| N9 | Magic bump | Load a 0xD3 (pre-fallback) record | Discarded once (current magic 0xD4) |

### 3.5 RH fallback (`RH_ESTIMATOR.h` + `DRYER_STATE.h`)

Reference model: `python tests/rh_fallback_sim.py` (28 checks). Unit tests below
describe the same rules at the C++ level.

| ID | Test | Procedure | Expected |
|---|---|---|---|
| RH1 | Zero-streak trigger | Four `0.00 kg` ticks, then a fifth | No fallback on the 4th; fallback on the **5th**, exactly once |
| RH2 | Missing-sample trigger | Feed 5 missing/invalid samples | `FLAG_LOADCELL_FAULT` + `FLAG_RH_FALLBACK`, water-loss update blocked |
| RH3 | Seed continuity | Fail at loss 18 % with target 60 % | RH progress starts at **30 %**, not 0 |
| RH4 | Monotonic progress | Fluctuating RH around the peak | `rhProgress` never decreases |
| RH5 | Estimate scale | Target 60 % vs target 0 | `rhWaterLoss = progress/100*60` or `progress/100*100` (no divide-by-zero) |
| RH6 | EDT cadence | Run fallback for 25 min | `estimatedEDT` changes only at the 10-minute marks; held in between |
| RH7 | EDT preservation | Fail the scale shortly before an RH refresh | Last load-cell EDT remains displayed until the first RH EDT |
| RH8 | Recovery count | 9 valid non-zero samples, then a 10th | No recovery at 9; recovery at **10**, water loss re-anchored |
| RH9 | Re-anchor | Fallback start with `initW = 0`, then valid weight | `initW` becomes the recovered weight, water loss = 0 |
| RH10 | Invalid RH | SHT31 invalid / NaN during fallback | `rhStatus = UNKNOWN`, last values held, no NaN/Inf |
| RH11 | No auto-complete | Hold RH progress ≥ 100 % for 60 s | Session stays `DRYING`; no COMPLETE |
| RH12 | Start in fallback | START with all samples `0.00 kg` | Session starts `DRYING`, `calcMode = RH_FALLBACK`, `initW = 0`, PID on |
| RH13 | Healthy path unchanged | Normal load cell session | `calcMode = LOADCELL`; RH runs in shadow only; water loss/EDT unchanged |
| RH14 | Persist mid-fallback | Save/restore during fallback | `FLAG_RH_FALLBACK` and estimates resume after reboot |

---

## 4. UART2 Load-Cell Link Tests (`LOADCELL_CONFIG.h`)

Host harness with fake `Serial2` and a simulated Uno that replies with the
line-oriented protocol (`WEIGHT_KG:`, `PONG`, `TARE:OK`, `CALIBRATION:COMPLETE`,
etc.).

| ID | Test | Procedure | Expected |
|---|---|---|---|
| U1 | Handshake at boot | `initLoadCell()` sends `ping`, expects `PONG` | Link marked UP after PONG, factor/offset requested |
| U2 | Polling cadence | Loop calls `updateLoadCell()`; `get-weight` every 150 ms | Request sent at interval; response parsed into `loadCellKg` |
| U3 | Tare round-trip | Call `tareLoadCell()` → sends `tare`, waits `TARE:OK`, then `offset:get` | Returns true, `_loadCellTareOffset` updated, fresh weight requested |
| U4 | Calibrate round-trip | Call `calibrateLoadCell(2.5)` → sends `calibrate:2500`, waits `CALIBRATION:COMPLETE` | Returns true, `_loadCellFactor` updated, fresh weight requested |
| U5 | Missing reply timeout | Uno stops replying; `updateLoadCell()` retries after `LOADCELL_RESPONSE_TIMEOUT_MS` | New `get-weight` sent after timeout; no deadlock |
| U6 | Link recovery | Link down at boot, Uno comes up later → periodic `ping` → PONG received | `_loadCellLinkUp` becomes true, factor/offset re-requested |
| U7 | Stream mode | `STREAM:ON` + `INTERVAL:500` → periodic `WEIGHT_KG:` from Uno | Controller echoes or logs according to `loadCellStreamEnabled` |
| U8 | Factor set/read | `factor:<f>` → `CAL_FACTOR_SET:<f>`; `factor:get` → `CAL_FACTOR:<f>` | Factor mirrored and persisted on Uno EEPROM |
| U9 | Offset restore | `offset:set:<n>` after session restore → `OFFSET:OK` | Zero reference pushed to Uno; fresh weight read |
| U10 | Bench passthrough | `UNO:status` from serial → forwarded to Uno, replies logged | No state corruption; lines printed to USB console |

---

## 5. Command-Handler Tests (`espnow_link.h` `handleCmd`)

Host harness with fake `getDryerState()` and spy `startPID()/stopPID()`/SSR flags.

| ID | Test | Procedure | Expected |
|---|---|---|---|
| C1 | TARE in IDLE | State IDLE, send `CMD_TARE_SCALE` | Accepted (scale tared) |
| C2 | TARE gated | State DRYING/PAUSED/COMPLETE, send TARE | **Ignored** (would destroy the zero reference) |
| C3 | CALIBRATE gated | Same gate as C2 | Accepted only in IDLE |
| C4 | Set temp | `CMD_SET_TEMPERATURE` with value | Setpoint updated **and** config persisted |
| C5 | Set water loss | `CMD_SET_WATER_LOSS` with value | Target updated, clamped 0–100, config persisted |
| C6 | Manual ends session | DRYING, send `CMD_HEATER_ON` | Session stopped (IDLE) **first**, then heater forced on |
| C7 | Manual in IDLE | IDLE, send `CMD_HEATER_ON`/`FAN_ON`/`EXHAUST_ON` | SSR flags reflect the override |
| C8 | Ring buffer order | Push 8 commands, drain | FIFO order, none lost |
| C9 | Ring buffer overflow | Push 10 commands, drain | First 8 kept (no corruption), 9th/10th dropped safely |

---

## 6. HMI Screen Checks

### 6.1 Automated (headless renderer — local `sim/`)

Rebuild the renderer and regenerate `docs/ui/*.png` after UI changes; visually
diff the outputs against the committed previews.

| ID | Screen | Check |
|---|---|---|
| H1 | Boot | "Multi-Purpose Dryer" title + subtitle render |
| H2 | Dashboard (idle & drying) | Live values, gauge needle, START/STOP/SET TEMP/HOW TO USE buttons; `LOADCELL` / `RH FALLBACK` mode badge; progress appended to state (`DRYING 42%`) |
| H3 | Control | Preset row from saved list, Custom, **+ Add** opens manager |
| H4 | Preset manager | Add (name + temp + water-loss), list with delete; keyboard hidden until the name field is tapped, hides on ✓/✗/backdrop; title-bar **X** closes |
| H5 | Analytics | Value header sits above the chart (no overlap); charts draw curves with data |
| H6 | Diagnostics | Sensor status + I2C + system info cards, RUN SENSOR TEST, TARE/CALIBRATE; Calc Mode / Dry Progress / RH Water Loss / Zero Streak rows; no power/version rows |
| H7 | HOW TO USE | Opens from dashboard, 10 step cards, back arrow returns |
| H8 | RH fallback display | Force fallback: water loss shows `~xx.x%` in yellow, EDT shows `EDT~`, weight shows `FAULT`, diagnostics shows `RH FALLBACK` + RH status |

### 6.2 On-device (at bring-up, after `bring-up-checklist.md` §2.4 pairing)

- Every nav path: Dashboard ⇄ Control ⇄ Analytics ⇄ Diagnostics, Dashboard → HOW TO USE → back.
- Preset lifecycle: add → appears in row → tap applies temp + water-loss on the
  controller (verify via serial) → delete → remains deleted after an HMI reboot (NVS).
- Optimistic UI: button press gives instant feedback; the 1 Hz status packet
  corrects it within a second.
- Completion popup appears when the controller auto-completes.
- **RH fallback:** unplug the HX711 / Uno mid-session → after ~5 s the dashboard shows
  `RH FALLBACK`, `~xx.x%`, `EDT~`, weight `FAULT`; heater/fans keep running; no
  completion popup. Reconnect after ~10 s → mode returns to `LOADCELL`. See
  [`rh-fallback.md`](rh-fallback.md) §8.3.

---

## 7. Regression Rules

- **After any change** to `espnow_protocol.h` in either folder: run P1–P8 **and**
  the `diff` (P8) — the copies must stay identical.
- **After any change** to `DRYER_STATE.h` / `espnow_link.h`: run the full unit
  suite (S, W, R, N, C).
- **After any change** to `LOADCELL_CONFIG.h`: run U1–U10.
- **After any HMI screen change**: regenerate screenshots (H1–H7) and re-run the
  on-device nav check at next flash.
- Report results in the commit message or PR — the bring-up checklist §6.4 records
  hardware results.