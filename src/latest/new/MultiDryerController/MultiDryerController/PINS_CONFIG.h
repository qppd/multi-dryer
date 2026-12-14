// PINS_CONFIG.h
// Multi Dryer Controller — centralized pin assignments (ESP32 38-pin DevKitC)
//
// Wiring plan: docs/schematic/hardware-wiring.md
//
// Boot/WiFi safety rules applied here:
//   - No strapping pins (0, 2, 4, 5, 12, 15) — flashing/boot always works.
//   - No flash pins (6-11), no UART0 (1/3), no GPIO 14 (PWM burst at boot).
//   - All outputs are forced LOW at the top of setup() → fail-safe OFF at boot.
//   - No analog reads on ADC2 pins (unusable while WiFi/ESP-NOW is active);
//     analog-capable pins are used as digital outputs only.

#ifndef PINS_CONFIG_H
#define PINS_CONFIG_H

// =========================
// SSR / Power Outputs
// =========================
// SSR1: PTC Heater (power stage)   → GPIO 25
// SSR3: Inlet Air Fan              → GPIO 26
// SSR4: Exhaust Fan                → GPIO 27
// (3-SSR build: SSR1 = heater, SSR3 = inlet fan, SSR4 = exhaust fan. The old
//  SSR2 exhaust-outlet channel was removed; venting is done by the exhaust fan
//  alone. GPIO 13 is now spare.)
#ifndef SSR1_PIN
#define SSR1_PIN 25
#endif

#ifndef SSR3_PIN
#define SSR3_PIN 26
#endif

#ifndef SSR4_PIN
#define SSR4_PIN 27
#endif

// =========================
// Load Cell link (Arduino Uno)
// =========================
// The HX711 is read, tared and calibrated by a dedicated Arduino Uno
// (src/latest/new/MultiDryerUno). The ESP32 only talks to it over UART2:
//   ESP32 GPIO17 (TX2) -> Uno D8 (SoftwareSerial RX)
//   ESP32 GPIO16 (RX2) <- Uno D7 (SoftwareSerial TX)  [5 V -> divider -> 3V3]
//   GND                <-> GND
// GPIO16/17 are spare on the WROOM-32 DevKitC; do NOT use them on a WROVER
// module (PSRAM). A common ground is required.
#ifndef LOADCELL_UART_RX_PIN
#define LOADCELL_UART_RX_PIN 16
#endif

#ifndef LOADCELL_UART_TX_PIN
#define LOADCELL_UART_TX_PIN 17
#endif

// =========================
// Sensors — I2C bus
// =========================
// SHT31 temperature/humidity sensor (I2C) — temperature feedback for PID control.
// NOTE: this is the ONLY I2C device. The controller ⇄ HMI link is ESP-NOW only
// (wireless). UART2 (GPIO16/17 above) is dedicated to the Uno load-cell node.
#ifndef SHT31_SDA_PIN
#define SHT31_SDA_PIN 21
#endif

#ifndef SHT31_SCL_PIN
#define SHT31_SCL_PIN 22
#endif

// Spare digital: GPIO 13, 18, 19, 23.
// Spare input-only (future analog, ADC1/WiFi-safe): GPIO 34, 35, 36, 39.
// GPIO 16/17 are reserved for the Uno load-cell UART2 (see above).

#endif // PINS_CONFIG_H
