# Multi Dryer — Hardware Wiring Plan (v1)

Target board: **ESP32 38-pin DevKitC** (ESP32-WROOM-32 module, no PSRAM — verify module type, see §5.3).
HMI board: **ESP32-S3 + touch** (separate board, communicates wirelessly via **ESP-NOW** — same transport the HMIDisplay reference already uses).
Load-cell node: **Arduino Uno** (dedicated HX711 reader, wired to ESP32's UART2).

Design goal: every pin on the controller is **boot-safe** (no strapping/flash/boot-PWM pins) and **WiFi-safe** (no analog use on ADC2 pins, which become unusable when WiFi/ESP-NOW is active).

---

## 1. Pin Allocation (final)

| Function | GPIO | Board label | Notes |
|---|---|---|---|
| **SSR1 — PTC heater** (power stage) | **25** | D25 | clean digital output |
| **SSR3 — inlet air fan** | **26** | D26 | clean digital output |
| **SSR4 — exhaust fan** | **27** | D27 | clean digital output |
| **HX711 — DOUT** (load cell data) | **33** | D33 | clean digital input (GPIO 35 also works, input-only) |
| **HX711 — SCK** (load cell clock) | **32** | D32 | clean digital output |
| **SHT31 — temp/humidity (I2C)** | **21 (SDA), 22 (SCL)** | | hardware I2C @100 kHz; temp feedback for PID (FishDryer baseline); driver: `SHT31_CONFIG.h` (0x44/0x45 auto-detect) |
| **UART2 RX** (load cell from Uno) | **16** | D16 | ESP32 RX ← Uno TX (D7) — 5 V needs divider to 3.3 V |
| **UART2 TX** (load cell to Uno) | **17** | D17 | ESP32 TX → Uno RX (D8) |
| Spare digital | 13, 18, 19, 23 | | 16/17 reserved for Uno; 18/19/23 = default VSPI |
| Spare input-only | 34, 35, 36, 39 | | future analog sensors (ADC1, WiFi-safe) |
| **Avoid — strapping pins** | 0, 2, 4, 5, 12, 15 | | see §3.1 |
| **Avoid — flash pins** | 6, 7, 8, 9, 10, 11 | | connected to SPI flash inside module |
| **Avoid — UART0** | 1 (TX), 3 (RX) | | USB-serial for flashing/debug only |

> Only **3 SSRs** in this build: SSR1 (heater, GPIO 25), SSR3 (inlet fan, GPIO 26), SSR4 (exhaust fan, GPIO 27). The exhaust outlet was dropped — venting is done by the exhaust fan (SSR4), and GPIO 13 (the previous exhaust SSR line) is now free as spare.
>
> **Do not connect anything to GPIO 14** for outputs: it emits a PWM burst at boot (would glitch an SSR). GPIO 1/3 also drive HIGH at boot — keep them free for the serial monitor.
>
> **UART2 (GPIO 16/17) is dedicated to the Arduino Uno load-cell node.** This frees the HX711 from the ESP32, so WiFi/ESP-NOW never blocks on load-cell reads.

---

## 2. Wiring Diagrams

### 2.1 AC Power Side (220 V)

```
AC-L ──┬─[F1 10A]──[Thermal cutoff]── SSR1 (load term.) ── PTC Heater ──┐
       ├─[F2  2A]── SSR3 (load term.) ── Inlet Fan ──────┤── AC-N
       └─[F3  2A]── SSR4 (load term.) ── Exhaust Fan ────┘
```

- **Fuse sizing:** 10 A on the heater branch (1500 W / 220 V ≈ 6.8 A → ~1.5×), 2 A on each fan branch. There is **no separate outlet branch** — the exhaust fan (SSR4) provides venting.
- **Thermal cutoff (mandatory):** a thermal fuse or bimetallic limit switch wired **in series with the PTC heater** branch, rated just above max chamber temperature. Protects against a stuck-on SSR or fan failure. Optionally add an NTC thermistor on a spare ADC1 pin (GPIO 34/36/39 — WiFi-safe) for a firmware over-temperature cutoff.

- Each SSR's **AC side is opto-isolated** from its DC input — the 220 V side never touches the ESP32 electrically.
- Use SSRs rated for **3–32 VDC input** (Fotek/Omron style) so the ESP32's 3.3 V logic drives them directly (≈5–10 mA).
- Mount SSRs on heat sinks; keep AC wiring physically separated from all low-voltage signal wiring (cable glands / separate ducting).

### 2.2 SSR Drive Circuit (per output × 3)

```
ESP32 GPIO ── SSR input (+)      SSR input (−) ── GND
```

- **Fail-safe is firmware-enforced:** every SSR pin is set `pinMode(OUTPUT); digitalWrite(LOW);` as the **first thing in `setup()`** (before WiFi/ESP-NOW init), so no SSR can energize until the firmware explicitly enables it.
- Verify the SSR's input triggers reliably at 3.3 V logic (3–32 VDC input types). If the module needs a higher drive level, use a 3.3 V-logic-compatible SSR rather than adding external driver circuitry.

### 2.3 Load Cell + HX711 + Arduino Uno

```
Arduino Uno        HX711 / ESP32        Notes
------            -----------          -----
D4  ────────── HX711 DT (DOUT)        |
D5  ────────── HX711 SCK               |
5V  ────────── HX711 VCC (or 3.3 V)   | HX711 is a 5 V board
GND ────────── HX711 GND               |
GND ────────── ESP32 GND (common ground)

D8  ───(TX)── ESP32 GPIO17 (TX2) → Uno D8 (SoftwareSerial RX)
D7  ───(RX)─── ESP32 GPIO16 (RX2) ← Uno D7 (SoftwareSerial TX)   [5 V → divider → 3.3 V]
```

**UART2 connection to Uno (with 5 V→3.3 V divider for RX):**
```
Uno D7 (TX, 5 V) ──[1k]──+──[2k]── GND,  tap at ESP32 GPIO16 (~3.3 V)
```

- The four 50 kg cells sum into **one bridge** on the single HX711 channel → 200 kg total capacity. With typical 350 Ω cells the paralleled bridge loads the 3.3 V rail with only ~87 Ω (≈38 mA) — fine for the onboard regulator.
- Load cell cables should be short, twisted, and away from AC/SSR wiring (noise immunity). Add a 100 nF decoupling cap across HX711 VCC–GND.
- **Arduino Uno runs the HX711_ADC library**, handling continuous polling, tare, and calibration. The ESP32 requests weight frames over UART2 (9600 baud) via line protocol (`get-weight`, `tare`, `calibrate:<g>`, etc.).

### 2.4 Controller ⇄ HMI (ESP-NOW, wireless)

```
Controller (ESP32 38-pin)          HMI (ESP32-S3 + touch)
        ┌─────────────────┐                ┌─────────────┐
        │ WiFi STA + ESP-NOW ════════════► │ WiFi STA    │
        └─────────────────┘                └─────────────┘
               GND (both boards) ── common ground recommended
```

- **No signal wires between the boards.** Protocol header `src/MultiDryerController/espnow_protocol.h` is byte-identical to the HMIDisplay reference, so the two sides interoperate as-is.
- Controller link driver: `src/MultiDryerController/espnow_link.h` — sends **EspNowStatusPacket** at 1 Hz carrying state, SHT31 temp/humidity, load cell weight (kg), water loss, setpoint, PID output, runtime and EDT; receives **EspNowCmdPacket** commands — the full protocol set (drying control, PID, calibration, manual overrides) is implemented.
- **MAC setup (one-time):**
  1. Boot controller → serial prints `[ESP-NOW] Controller MAC (copy to HMI CONTROLLER_PEER_MAC): XX:…`
  2. Paste into `CONTROLLER_PEER_MAC` in the HMI's `src/MultiDryerHMI/serial_protocol.cpp`
  3. Boot HMI → serial prints `[HMI] HMI MAC (paste into controller HMI_PEER_MAC): YY:…`
  4. Paste into `HMI_PEER_MAC` in the controller's `src/MultiDryerController/espnow_link.h`, re-flash controller

  The repo ships with one bench pair's MACs filled in — replace both when flashing different boards. An all-zero peer is detected and reported instead of being silently added.
- Set both to the same channel (`ESPNOW_WIFI_CHANNEL`, default 1).
- **ESP-NOW is the ONLY board-to-board transport** — no UART and no I2C between controller and HMI (decision 2026-08-07). GPIO 16/17 stay free for the Uno load cell node.

### 2.5 SHT31 Temperature/Humidity (part of the controller)

```
SHT31  SDA ── GPIO 21      SHT31  SCL ── GPIO 22      VIN ── 3V3      GND ── GND
```

- Address **0x44** (default) or **0x45** (ADDR pin HIGH) — the firmware probes both at boot and re-probes after 3 failed reads. Driver: `src/MultiDryerController/SHT31_CONFIG.h` (**Adafruit_SHT31**, hardware I2C @100 kHz, 2 s poll, I2C bus scan logged on failure; CRC/status handled by the library).
- Temp feedback feeds PTC control/PID, and temp/humidity are reported to the HMI over ESP-NOW.

---

## 3. Boot Compatibility — Why This Allocation Is Safe

> Note: GPIO 21/22 (SHT31 I2C) are clean digital pins with no boot behavior — they are safe as an I2C bus.

### 3.1 Strapping pins avoided

| GPIO | Strapping behavior | Consequence if used carelessly |
|---|---|---|
| 0 | LOW at reset → download mode | device won't boot from flash |
| 2 | must be floating/LOW at reset | pull-ups (e.g., SSR input) can break flashing |
| 4 | JTAG source select | boot behavior changes with external pull |
| 5 | must be HIGH at reset | a pulldown on it can trap the board in SD boot |
| 12 | boot fails if HIGH at reset | external pull-ups can brick boot |
| 15 | must be HIGH at reset | pulldowns can hang boot |

None of 0/2/4/5/12/15 appear in the allocation.

### 3.2 Flash pins avoided

GPIO 6–11 are bonded to the module's SPI flash — never available. Not used.

### 3.3 No boot-PWM/HIGH pins used for outputs

GPIO 1, 3 (serial), 5, 14, 15 drive HIGH or PWM at reset. An SSR on GPIO 14 could click/pulse briefly at every power-on; we avoid that class entirely. All SSR lines are plain, clean GPIOs, and the firmware forces them LOW at the top of `setup()`, so outputs stay OFF until explicitly enabled.

### 3.4 UART0 untouched

GPIO 1/3 remain free → flashing and serial debugging always work with peripherals connected.

### 3.5 UART2 dedicated to load cell

GPIO 16/17 are reserved for the Arduino Uno load-cell node. This enables the controller to use WiFi/ESP-NOW without worrying about HX711 timing blocking the radio.

### 3.6 Verify with the boot checklist (§7)

---

## 4. WiFi / ESP-NOW Compatibility

1. **No analog reads on ADC2 pins.** With WiFi (or ESP-NOW) active, ADC2 (GPIO 4, 0, 2, 15, 13, 12, 14, 27, 25, 26) returns invalid values. The plan deliberately uses ADC2-capable pins (13/26/27; 25 stays spare) as **digital outputs only**, and the load cell path is fully digital on the Uno (HX711 connected to Uno, not ESP32). Nothing depends on ADC2 analog on the controller.
2. **Future analog sensors** must use ADC1 (GPIO 32–39): GPIO 34, 36, 39 stay reserved for that.
3. **ESP-NOW needs WiFi STA mode** (`WiFi.mode(WIFI_STA)`), which the reference HMI already does. No conflicts with the chosen pins.
4. If the controller ever connects to a real network (OTA, telemetry), same rules apply — no changes needed to the pin map.

---

## 5. Power & Isolation Notes

### 5.1 Low-voltage supply
- **220 VAC → 12 V / 5 A** mains PSU → 12 V rail.
- **12 V → 5 V / 3 A** buck converter → ESP32 **5V** pin. The DevKitC's onboard regulator makes 3.3 V.
- Optional 5 V for HX711: see below.

### 5.2 HX711 supply (on Arduino Uno)
- **HX711 VCC → 5V** (Uno native) or **3.3V** (if preferred). Direct logic levels from Uno's 5 V pins.
- DOUT floating when the HX711 is unpowered (Uno input) — firmware gates reads on the HX711_ADC conversion/readiness timeout so a floating DOUT is never treated as a valid weight.

### 5.3 Verify module type (important!)
- 38-pin DevKitC boards ship with **WROOM-32** (GPIO 16/17 free) or **WROVER** (GPIO 16/17 used by PSRAM — do not use them). The allocation above lists 16/17 for the Uno link; nothing critical depends on them.

### 5.4 General safety
- One common ground: 12 V PSU GND → buck GND → ESP32 GND → Uno GND → HX711 GND. If the HMI is on a separate PSU, tie the two boards' grounds (ESP-NOW is wireless, but shared reference is safer for any shared lines).
- Fuses on every AC branch (§2.1), correct wire gauge, heatsinks on SSRs.
- Never route 220 V wiring near signal pins; keep ≥ 6 mm separation on any custom PCB.

---

## 6. Suggested BOM

| Item | Spec | Qty |
|---|---|---|
| ESP32 38-pin DevKitC (WROOM-32) | 38-pin, WROOM (verify) | 1 |
| SSR-40DA (3–32 VDC input / 220 VAC output) | Fotek-style 40 A, one per branch | 3 |
| PTC heater | 1500 W | 1 |
| Inlet + exhaust fans | 220 VAC axial fans | 2 |
| HX711 breakout | 24-bit ADC | 1 |
| Load cells | 4 × 50 kg, 4-wire (summed bridge) | 4 |
| SHT31 breakout | I2C temp/humidity, 0x44/0x45 auto-detect | 1 |
| Arduino Uno | For HX711 control (or similar ATmega328P) | 1 |
| 220 VAC → 12 V PSU | 5 A | 1 |
| 12 V → 5 V buck converter | 3 A | 1 |
| Fuses | 10 A / 2 A / 2 A | 3 |
| Wire, terminals, heatsinks, enclosure | — | — |

---

## 7. Verification Checklist

1. **Boot test:** with everything connected, open the serial monitor — board must boot normally (no download-mode loop, no crash). 
2. **Fail-safe test:** with everything connected, power on and confirm **no SSR/load toggles** during the boot window — the firmware forces every SSR pin LOW at the top of `setup()`, before WiFi/ESP-NOW init.
3. **Flash test:** `esptool.py chip-id` / Arduino upload must succeed with peripherals attached (proves no strapping pin is loaded down).
4. **WiFi/ESP-NOW test:** enable ESP-NOW (or run `WiFi.scanNetworks()`) with SSRs + Uno connected — no hangs, and control still works (proves ADC2/WiFi rule is not violated).
5. **Load cell test:** Uno link up check — weight polling works via UART2; send TARE then CALIBRATE:<kg> (FishDryer protocol) — weight reads correctly on the HMI.
6. **Output test:** toggle SSR1/SSR3/SSR4 (populated SSRs) from the HMI one at a time; verify with a multimeter/clamp meter on the AC side.
7. **Thermal test:** confirm the thermal cutoff clears the heater branch at its rated temperature (simulate by heating the limit switch).
8. **setup() order test:** confirm SSR pins are forced LOW at the top of `setup()`, before WiFi/ESP-NOW init — no SSR toggles during boot.