# MultiDryerUno — load-cell node (Arduino Uno)

Arduino Uno firmware for the Multi Dryer. It owns the HX711 load cell:
continuous readings, tare, calibration and EEPROM persistence. The ESP32
controller (`../MultiDryerController`) only requests weight frames over UART2,
so no HX711 bit-banging or calibration blocks the Wi-Fi/ESP-NOW loop.

Derived from the tested `references/SerialCommUnotoEsp32/SerialCommUnotoEsp32`
sketch; the protocol was extended with `tare`, direct `calibrate:<grams>`,
factor/offset access and a link check. The reference ESP32 passthrough sketch
is not needed — the controller firmware is the ESP32 side.

## Wiring

| Arduino Uno | HX711 / ESP32 | Notes |
|---|---|---|
| D4  | HX711 DT (DOUT) | |
| D5  | HX711 SCK | |
| 5V  | HX711 VCC | HX711 is a 5 V board |
| GND | HX711 GND | |
| D8  | ESP32 GPIO17 (TX2) | Uno SoftwareSerial RX |
| D7  | ESP32 GPIO16 (RX2) | Uno SoftwareSerial TX — **divide 5 V to ~3.3 V** |
| GND | ESP32 GND | common ground required |

Divider for D7 → ESP32 GPIO16: `D7 --[1k]--+--[2k]-- GND`, tap at ESP32 GPIO16.

## Flashing

Open `MultiDryerUno.ino` in the Arduino IDE, select **Arduino Uno**, install the
**HX711_ADC** library by Olav Kallhovd, and upload. USB serial is 115200 baud;
the ESP32 link is 9600 baud.

## ESP32 ⇄ Uno protocol (9600 8N1, newline terminated)

| ESP32 sends | Uno replies |
|---|---|
| `ping` | `PONG` |
| `get-weight` | `WEIGHT_KG:<kg>` (3 decimals) |
| `tare` | `TARE:STARTED`, `TARE:OK`, `TARE_OFFSET:<n>` (or `TARE:TIMEOUT`) |
| `calibrate:<grams>` | `CALIBRATION:CALCULATING`, `CALIBRATION:SUCCESS`, `CAL_FACTOR:<f>`, `EEPROM:SAVED`, `CALIBRATION:COMPLETE` (or `CALIBRATION:FAILED`) |
| `factor:get` | `CAL_FACTOR:<f>` |
| `factor:<f>` | `CAL_FACTOR_SET:<f>` |
| `offset:get` | `TARE_OFFSET:<n>` |
| `offset:set:<n>` | `OFFSET:OK`, `TARE_OFFSET:<n>` |
| `reset-cal` | `CAL:RESET`, `CAL_FACTOR:<default>` |
| `status` | `STATUS:...` lines ending with `STATUS:END` |
| `cal-weight` | interactive calibration (reference flow, grams) |

Errors are reported as `ERROR:<reason>`.

## Calibration

Normal use is from the HMI diagnostics screen:

1. Tap **TARE SCALE** with the platform empty.
2. Place the known reference weight.
3. Enter the weight in kg and tap **CALIBRATE**.

The Uno computes the factor (counts per gram), applies it and saves it to
EEPROM. The tare offset is also saved, so the zero reference survives an Uno
reboot.

Bench alternative (ESP32 USB serial console, same commands as before):

```
TARE
CALIBRATE:20.5        # kg, converted to grams for the HX711_ADC calibration
STATUS
UNO:status            # raw Uno protocol query
UNO:calibrate:2000    # direct Uno calibration with 2000 grams
```

The Uno USB serial is output-only (echoes every reply for monitoring); commands
are accepted on the ESP32 link.

The default factor is `-10697.956054 / 1000` counts/g (the Multi Dryer's known
200 kg cell value, converted to grams). It is only used until a calibration is
stored.
