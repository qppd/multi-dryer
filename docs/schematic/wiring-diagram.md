# Multi Dryer — Wiring Diagram

## Fritzing schematic (primary)

The canonical schematic is maintained in Fritzing:

- **Source (editable):** [`multidryer.fzz`](multidryer.fzz) — open in [Fritzing](https://fritzing.org) (made with 0.9.3b)
- **Exported view:** [`multidryer_schematic.png`](multidryer_schematic.png) — schematic-view render
- Reflects the **current 3-SSR build** with **Arduino Uno load-cell node** (3× SSR-40DA, 1500 W PTC heater, 4× 50 kg load cells on Arduino Uno HX711, 220 VAC → 12 V PSU + LM2596 buck to 5 V, fused AC branches)

> The `.fzz` is the source of truth for the schematic. Re-export the PNG
> (`File → Export → PNG`) after every edit and commit both together.

> Pin numbers are defined in `src/MultiDryerController/PINS_CONFIG.h` and listed
> in [`hardware-wiring.md`](hardware-wiring.md) — if the drawing disagrees with
> those, the firmware map wins (update the Fritzing file to match).

## Arduino Uno Load Cell Node

The Uno runs the HX711_ADC library and communicates with the ESP32 over UART2:

```
Arduino Uno        HX711 / ESP32
D4  ────────── HX711 DT (DOUT)
D5  ────────── HX711 SCK
5V  ────────── HX711 VCC
GND ────────── HX711 GND

D8  ───(TX)── ESP32 GPIO17 (TX2) → Uno D8 (SoftwareSerial RX)
D7  ───(RX)─── ESP32 GPIO16 (RX2) ← Uno D7 (SoftwareSerial TX)   [5 V → divider → 3.3 V]
GND ────────── ESP32 GND (common ground)

Divider for D7 → ESP32 GPIO16: `D7 --[1k]--+--[2k]-- GND`, tap at ESP32 GPIO16 (~3.3 V).
```

The Uno firmware is at `src/MultiDryerUno/MultiDryerUno.ino`.

## Interactive schematic (secondary)

Cirkit Designer project:

**https://app.cirkitdesigner.com/project/9d03db5a-37c8-4f46-ac3f-7d5821ce26ce**

> Requires a Cirkit Designer account/login to view.

> ⚠️ **Status:** the saved Cirkit project still shows the **old 4-SSR design**
> (4 SSRs, 5 V PSU, single load cell, exhaust outlet, fuses 10/5/2/2 A).
> It has been superseded by the Fritzing schematic above. The checklist
> below is kept for reference if the Cirkit project is ever refreshed.

---

## Cirkit update checklist — 3-SSR build with Arduino Uno load cell node

Edit the project in the Cirkit Designer editor, then save + re-share the link.

### Parts (swap these)

| # | In the project now | Change to | Qty |
|---|---|---|---|
| 1 | SSR modules ×4 (mixed 25/10 A) | **SSR-40DA, 40 A — 3–32 VDC input / 220 VAC output** | **3** |
| 2 | PTC heater 500–2000 W | **PTC heater, 1500 W** | 1 |
| 3 | Load cell ×1 (1–50 kg) | **Load cells ×4 (50 kg each)**, wired as a summed full-bridge (all E+/E−/A+/A− paralleled to Uno HX711) | **4** |
| 4 | HX711 module | **Remove HX711 from ESP32 side** (now on Arduino Uno) | 0 |
| 5 | 5 V isolated PSU | **220 VAC → 12 V / 5 A PSU** + **12 V → 5 V / 3 A buck converter** | 1 + 1 |
| 6 | Arduino Uno (optional) | **Arduino Uno** (dedicated HX711 node with UART2 to ESP32) | 1 |
| 7 | Fuses 10 A / 5 A / 2 A / 2 A | **10 A (heater) / 2 A (inlet fan) / 2 A (exhaust fan)** — delete the 5 A outlet fuse | **3** |
| 8 | Exhaust outlet + its SSR | **Remove entirely** — venting is the exhaust fan (SSR4) | 0 |

### Connections (re-wire these)

1. **AC side** — remove the SSR2 branch (`F2 5A fuse → SSR2 → exhaust outlet`).
   Remaining branches, all returning to AC-N:
   ```
   AC-L ──┬─[F1 10A]──[Thermal cutoff]── SSR1 ── PTC Heater ──┐
          ├─[F2  2A]── SSR3 ── Inlet Fan ─────────────────────┤── AC-N
          └─[F3  2A]── SSR4 ── Exhaust Fan ───────────────────┘
   ```
2. **SSR inputs (3.3 V logic)** — SSR(+) → GPIO, SSR(−) → GND:
   - SSR1 → **GPIO 25** (heater)
   - SSR3 → **GPIO 26** (inlet fan)
   - SSR4 → **GPIO 27** (exhaust fan)
   - **GPIO 13 is now spare** (previous exhaust-fan SSR line)
3. **Load cells + HX711 on Arduino Uno** — four cells paralleled into one HX711:
   - Each cell: Red→E+, Black→E−, Green→A+, White→A−, Shield→GND (all E+/E−/A+/A− tied together)
   - HX711: DOUT→**Arduino D4**, SCK→**Arduino D5**, VCC→**5V**, GND→GND
   - Uno ↔ ESP32 UART2: Uno D8 (TX) → ESP32 GPIO17, Uno D7 (RX) ← ESP32 GPIO16 (via 1k/2k divider)
4. **SHT31** — SDA→**GPIO 21**, SCL→**GPIO 22**, VIN→3V3, GND→GND (firmware auto-detects 0x44/0x45)
5. **Power** — 220 VAC → PSU → **12 V rail** → buck converter input; buck output **5 V** → ESP32 **5V** pin (onboard regulator makes 3.3 V). Common ground: 12 V PSU GND → buck GND → ESP32 GND → Uno GND → HX711 GND.

### Verify after editing

- Only 3 SSR devices in the parts list; no exhaust-outlet branch or 5 A fuse.
- GPIO 25/26/27 drive the three SSRs; GPIO 13 is unconnected.
- Heater branch: `F1 10A → thermal cutoff → SSR1 → PTC heater (1500 W)`.
- Low-voltage side: PSU → 12 V → buck → 5 V → ESP32.
- Arduino Uno present with HX711, connected via UART2 divider to ESP32.