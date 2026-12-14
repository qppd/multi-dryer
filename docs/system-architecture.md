# System Architecture

High-level architecture of the Multi Dryer: two wireless links (ESP-NOW + Uno UART), one shared protocol, and the module/data-flow design of each firmware.

> Diagrams: [`diagrams/block-diagram.md`](diagrams/block-diagram.md) ·
> [`diagrams/flow-chart.md`](diagrams/flow-chart.md) ·
> Protocol: [`api/espnow-protocol.md`](api/espnow-protocol.md) ·
> Stack: [`stacks/tech-stack.md`](stacks/tech-stack.md)

---

## 1. Overview

The system is a **three-board distributed design** with separate concerns:

```
┌───────────────────────────────┐        ESP-NOW (wireless)        ┌───────────────────────────────┐
│        CONTROLLER             │ ◄══════════════════════════════► │             HMI              │
│   ESP32 38-pin (WROOM-32)     │    status 1 Hz / commands      │   ESP32-S3 + 7" touch LCD   │
│                               │                                  │                               │
│  sensing · control · safety   │                                  │  display · input · state     │
└───────────────────────────────┘                                  └───────────────────────────────┘
                        │
                        │ UART2 (GPIO16/17, 9600 baud)
                        ▼
┌───────────────────────────────────┐
│        LOAD-CELL NODE             │
│      Arduino Uno                  │
│  HX711 ADC + Tare/Calibration     │
│  EEPROM persistence               │
└───────────────────────────────────┘
```

- The **controller** is the brain: it owns the sensors, the PID, the drying
  state machine, and the safety rules. It never needs the HMI to operate safely.
- The **HMI** is the face: LVGL touchscreen UI, optimistic button feedback, and
  display of controller data. It never makes control decisions.
- The **load-cell node** is the HX711 owner: continuous polling, tare, calibration,
  and factor/offset persistence in EEPROM. The ESP32 requests weight frames over
  UART2 and forwards tare/calibrate commands from the HMI.
- The only link between controller and HMI is **ESP-NOW** — no UART, no I2C between
  those boards. Each board's serial (UART0) is local flashing/debug only.

**Why three boards?** The 38-pin ESP32 runs the real-time control loop with clean
GPIOs for the SSRs and sensors; the ESP32-S3 runs the display without sharing
the controller's I/O; the Arduino Uno manages the HX711 without blocking WiFi.
ESP-NOW and UART2 keep them physically independent (no wiring, no ground loops
in the mains enclosure, no WiFi/HX711 timing conflicts).

---

## 2. Controller Architecture

Modules in `src/MultiDryerController/MultiDryerController/`, roughly in init order:

| Module | Responsibility |
|---|---|
| `MultiDryerController.ino` | Entry point: init sequence (pins → load cell → SHT31 → PID → drying → ESP-NOW) and the main loop |
| `PINS_CONFIG.h` | Boot/WiFi-safe pin assignments (SSR1/3/4 on 25/26/27, HX711 on Uno via UART2) |
| `SHT31_CONFIG.h` | SHT31/SHT30 driver via **Adafruit_SHT31** (I2C @100 kHz, 2 s poll, 0x44/0x45 auto-detect, re-probe after 3 fails) → `getTemperature()` / `getHumidity()` |
| `LOADCELL_CONFIG.h` | Remote HX711 client: polls weight frames from Arduino Uno over UART2, forwards tare/calibration requests, caches last sample |
| `PID_CONFIG.h` | PID_v1 temperature control + **vent safety guard** |
| `DRYER_STATE.h` | State machine, water-loss math, runtime/EDT, load-cell fault detection, RH fallback entry/recovery, NVS session & config persistence |
| `RH_ESTIMATOR.h` | RH-only estimator: absolute humidity, baseline/excess, progress, estimated water loss and 10-minute EDT (monitoring only) |
| `espnow_link.h` | ESP-NOW: 1 Hz status broadcast, 8-slot command ring buffer |
| `espnow_protocol.h` | Shared packet protocol (byte-identical copy) |

### 2.1 Data flow (per loop iteration)

```
SHT31 ──► temperature/humidity ─┐
                                ├─► PID (PID_CONFIG) ─► SSRs (heat/vent)
HX711 (via Uno UART2) ──► weight (1 Hz cache) ─┤        ▲ setpoint
                                └─► DRYER_STATE (state machine, water loss)
                                        │  └─ load-cell fault ─► RH_ESTIMATOR (monitoring only)
                                        │
espnow_link ◄── status packet (1 Hz) ───┘   commands ──► state machine / PID / manual
```

### 2.2 Safety architecture

1. **Boot fail-safe** — firmware forces all SSR pins LOW as the first step
   of `setup()`: nothing energizes during boot.
2. **Sensor-fail vent guard** — if `sht31OK` is false, `pidCOMPUTE()` forces
   heater + inlet fan OFF and vents (exhaust fan on): a dead sensor can
   never cause full-power heating.
3. **State-machine/manual arbitration** — any manual command ends an active
   session first, so PID and manual control never fight.
4. **TARE/CALIBRATE gate** — calibration is blocked unless IDLE, so a boot-time
   TARE can't destroy a restored session's zero reference.
5. **Hardware thermal cutoff** — thermal fuse/limit switch in series with the
   PTC heater branch (outside firmware).
6. **RH fallback is monitoring only** — a failed or stuck load cell switches
   progress/EDT/loss to humidity estimates, but heater/fan interlocks are
   unchanged and auto-complete is disabled on estimated data. See
   [`guides/rh-fallback.md`](guides/rh-fallback.md).

---

## 3. Load-Cell Node Architecture (Arduino Uno)

| Module | Responsibility |
|---|---|
| `MultiDryerUno.ino` | Owns HX711 (DOUT→D4, SCK→D5), continuous polling, tare, calibration, EEPROM persistence; line protocol at 9600 baud over SoftwareSerial (D7/D8 ↔ ESP32 GPIO16/17 with 5 V→3.3 V divider) |

### Serial protocol (9600 8N1, newline terminated)

ESP32 → Uno | Uno → ESP32
---|---
`ping` | `PONG`
`get-weight` | `WEIGHT_KG:<kg>` (3 decimals) |
`tare` | `TARE:STARTED`, `TARE:OK`, `TARE_OFFSET:<n>` |
`calibrate:<grams>` | `CALIBRATION:CALCULATING`, `CALIBRATION:SUCCESS`, `CAL_FACTOR:<f>`, `EEPROM:SAVED`, `CALIBRATION:COMPLETE` |
`factor:get` | `CAL_FACTOR:<f>` |
`factor:<f>` | `CAL_FACTOR_SET:<f>` |
`offset:get` | `TARE_OFFSET:<n>` |
`offset:set:<n>` | `OFFSET:OK`, `TARE_OFFSET:<n>` |
`reset-cal` | `CAL:RESET`, `CAL_FACTOR:<default>` |
`status` | `STATUS:...` lines ending with `STATUS:END` |

Errors are reported as `ERROR:<reason>`.

The Uno persists both the calibration factor and the tare offset in its EEPROM.
The ESP32 additionally stores the offset in NVS as part of the drying session,
so a session restore re-applies the same zero point even if the Uno was re-flashed.

---

## 4. HMI Architecture

Modules in `src/MultiDryerHMI/`:

| Module | Responsibility |
|---|---|
| `MultiDryerHMI.ino` | Entry point |
| `serial_protocol.*` | ESP-NOW transport: senders + `applyStatusPacket` (packet → `dryerData`) |
| `drying_presets.*` | Named product presets in HMI NVS (namespace `presets`) |
| `dryer_data.h` | Data model — the single source the screens read |
| `screen_manager.*` | Screen navigation |
| `boot_screen` / `dashboard` / `control` / `manual_operation` / `analytics` / `diagnostics` / `alert_popup` | LVGL screens |
| `ui_optimistic_state.*` | Instant UI feedback on button press, corrected by the next 1 Hz status |
| `lvgl_v8_port.*`, `ui_theme.h`, `ui_styles.*` | LVGL port, theme, styles |
| `esp_panel_board_custom_conf.h` | Display/touch board config (Waveshare-7″) |

### 4.1 UI data flow

```
ESP-NOW status ──► applyStatusPacket ──► dryerData ──► screens (2 s UI refresh)
ESP-NOW command ◄── button callbacks ◄── optimistic state ── touch input
```

---

## 5. Communication Architecture

- **Transport 1:** ESP-NOW over Wi-Fi STA, channel 1, no network connection between controller and HMI.
- **Transport 2:** UART2 (9600 baud) between controller and Arduino Uno for weight data.
- **Packets:** packed binary structs + XOR checksum (see `espnow_protocol.h`).
  - `EspNowStatusPacket` (46 B) — controller → HMI, 1 Hz; carries `calcMode`,
    `rhStatus`, zero-streak and RH-estimated loss/progress for fallback display.
  - `EspNowCmdPacket` (7 B) — HMI → controller, on demand.
- **Reliability:** status is periodic (a missed packet self-heals); commands are
  queued in an 8-slot ring buffer so bursts are never dropped while the loop is
  busy (Arduino Uno communication, SHT31 read). ESP-NOW ACK tracks `hmiReachable`.
- **Core 3.x compatibility:** both sides use the IDF 5.x
  `esp_now_recv_info_t*` receive callback and read their own MAC with
  `esp_wifi_get_mac()` (falling back to `esp_read_mac()`), so pairing works even
  when the Wi-Fi driver is still starting up.
- **Authoritative data:** runtime, EDT, water loss, and weight always come from
  the controller — the HMI never recomputes them.

---

## 6. Persistence Architecture (NVS)

| Namespace | Keys | Contents | Written by |
|---|---|---|---|
| `loadcell` | `factor_v2` | Calibration factor (counts/kg) | `CALIBRATE:<kg>` / `FACTOR:<value>` |
| `drying` | `magic`, `state`, `initW`, `runMs`, `wlTgt`, `setpt`, `hxoff` | Active session: state, initial weight, elapsed runtime, water-loss target, setpoint, **HX711 raw offset** | session transitions + every 30 s while drying |
| `drying` | `magic`, `wlTgt`, `setpt` | Idle config (survives reboot with no session) | `SET_TEMPERATURE` / `SET_WATER_LOSS` |
| `presets` (HMI) | `count`, `n0`…`n7`, `t0`…`t7`, `w0`…`w7` | Named drying presets: name, temperature, water-loss target (max 8) | Preset manager add/delete |

**Arduino Uno EEPROM:**

| Address | Content |
|---|---|
| 0 | Calibration factor (counts/kg) |
| 16 | Tare offset with magic `0x4D445431UL` ("MDT1") |

Restore rules: valid `magic` + non-IDLE `state` → resume session (re-apply
offset, PID back on if DRYING). Config keys restore in every boot. Session
completion/stop clears the state marker only — config keys are preserved.

Presets live on the **HMI**, not the controller: selecting one just sends
`SET_TEMPERATURE` + `SET_WATER_LOSS`. The **Custom** option is not a stored
preset — it exposes the manual +/− row. Presets are seeded with the classic
profiles on first boot and survive HMI re-flashes that preserve NVS.

---

## 7. Key Design Decisions

| Decision | Rationale |
|---|---|
| ESP-NOW instead of wires | No inter-board wiring, no ground loops; same transport as the HMI reference baseline |
| Controller owns all safety | The dryer remains safe even if the HMI is dead or absent |
| Arduino Uno for load-cell | HX711 polling doesn't block WiFi/ESP-NOW; 9600 baud is plenty for 10 SPS |
| 1 Hz weight cache in the state machine | Single read source → status packet and water-loss math always agree |
| NVS offset saved with the session | Survives full power cycles where HX711 offset drifts — no re-tare |
| Optimistic HMI UI | Feels instant; the 1 Hz status packet is the correction source |
| Boot-safe pin map | No strapping/flash/ADC2 pins → flashing and WiFi always work with peripherals attached |