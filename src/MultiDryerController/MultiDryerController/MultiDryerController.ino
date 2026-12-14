// MultiDryerController.ino
// ESP32 38-pin controller.
// Hardware wiring: docs/schematic/hardware-wiring.md
// Pin map:         PINS_CONFIG.h
// Protocol:        espnow_protocol.h (shared with the HMI, keep byte-identical)

#include "PINS_CONFIG.h"
#include "SHT31_CONFIG.h"
#include "LOADCELL_CONFIG.h"
#include "PID_CONFIG.h"
#include "DRYER_STATE.h"
#include "espnow_protocol.h"
#include "espnow_link.h"

// ── Shared SHT31 state (consumed by SHT31_CONFIG.h) ──────────────────────────
bool   sht31OK             = false;
float  CURRENT_HUMIDITY    = 0.0f;
double CURRENT_TEMPERATURE = 0.0;

// ── PID state (consumed by PID_CONFIG.h) ─────────────────────────────────────
// Default 0.0 = heater stays off until the HMI sends a target temperature.
double TEMPERATURE_SETPOINT = 0.0;
double PID_OUTPUT           = 0.0;

unsigned long _lastStatusPrint = 0;

const char* stateName(uint8_t s) {
  switch (s) {
    case DSTATE_IDLE:     return "IDLE";
    case DSTATE_DRYING:   return "DRYING";
    case DSTATE_PAUSED:   return "PAUSED";
    case DSTATE_COMPLETE: return "COMPLETE";
    default:              return "?";
  }
}

const char* rhStatusName(uint8_t s) {
  switch (s) {
    case RH_STATUS_HEATING: return "HEATING";
    case RH_STATUS_DRYING:  return "DRYING";
    case RH_STATUS_PLATEAU: return "PLATEAU";
    case RH_STATUS_DRY:     return "DRY";
    default:                return "UNKNOWN";
  }
}

// ── SSR driver (declared extern in PID_CONFIG.h) ─────────────────────────────
// SSR1 = PTC heater, SSR3 = inlet fan, SSR4 = exhaust fan (3-SSR build)
//
// ssrStateFlags mirrors the REAL output state (used by the ESP-NOW status
// packet so the HMI always shows what is actually energized — PID-driven or
// manual override). Bit layout matches FLAG_HEATER / FLAG_FAN / FLAG_EXHAUST
// from espnow_protocol.h.
uint8_t ssrStateFlags = 0;

void operateSSR(int relayIndex, bool state) {
    int pin;
    uint8_t flag;
    switch (relayIndex) {
        case 1: pin = SSR1_PIN; flag = FLAG_HEATER; break;
        case 3: pin = SSR3_PIN; flag = FLAG_FAN; break;
        case 4: pin = SSR4_PIN; flag = FLAG_EXHAUST; break;
        default: return;
    }
    digitalWrite(pin, state ? HIGH : LOW);
    if (state) ssrStateFlags |= flag;
    else       ssrStateFlags &= (uint8_t)~flag;
}

void setup() {
  Serial.begin(115200);
  delay(200);

  // Fail-safe: force all SSR outputs OFF before anything else — SSR inputs
  // float (high-Z) during the ~1 s boot window, so pins are driven LOW as
  // the first step of setup(), before WiFi/ESP-NOW init.
  pinMode(SSR1_PIN, OUTPUT); digitalWrite(SSR1_PIN, LOW);
  pinMode(SSR3_PIN, OUTPUT); digitalWrite(SSR3_PIN, LOW);
  pinMode(SSR4_PIN, OUTPUT); digitalWrite(SSR4_PIN, LOW);

  // Load cell link FIRST: UART2 to the Arduino Uno that owns the HX711.
  // initLoadCell() only brings up the serial link and verifies the Uno with a
  // ping — the Uno does all HX711 polling, tare and calibration locally.
  //
  // The controller tares itself below on a cold boot when no session was
  // restored. The HMI no longer sends a boot-time TARE: doing so could zero
  // out product already on the platform and corrupt the water-loss reference.
  // TARE from the HMI diagnostics screen still works normally after boot.
  initLoadCell();   // remote HX711 on Arduino Uno (UART2 GPIO16/17)
  loadCellPrintHelp();
  initSHT31();      // temperature/humidity (I2C 21/22)
  initPID();        // PTC heater temperature control (starts in MANUAL = off)
  initDrying();     // drying state machine (IDLE / restored session)

  // Zero the scale on boot ONLY when no drying session was restored. The HMI
  // no longer tares at boot, so a controller-only reboot (e.g. after flashing)
  // would otherwise leave tareOffset = 0 and the HMI would show 0.0 kg forever.
  // An active session keeps its saved zero reference instead.
  if (getDryerState() == DSTATE_IDLE) {
    tareLoadCell();
  }

  initEspNow();     // wireless link to the HMI board
}

void loop() {
  // Load cell link: services UART2 and requests a new weight frame from the
  // Uno every 150 ms. readLoadCell() elsewhere is a cheap cache lookup.
  updateLoadCell();

  // Non-blocking SHT31 read state machine — call every iteration
  updateSHT31();

  // PID: compute + drive SSRs (PID_v1 throttles itself to its 1 s sample time)
  pidCOMPUTE();

  // Drying state machine: 1 Hz tick (weight cache, water loss, auto-complete)
  updateDrying();

  // ESP-NOW: process HMI commands + send periodic status packets (1 Hz)
  espnowUpdate();

  // USB serial: bench commands (TARE / CALIBRATE / STATUS ...) + weight stream
  loadCellSerialTask();

  // Debug print every 5 s — mirrors what the HMI receives over ESP-NOW
  unsigned long now = millis();
  if (now - _lastStatusPrint >= 5000) {
    _lastStatusPrint = now;
    char sht[12];
    if (getSHT31Address()) snprintf(sht, sizeof(sht), "0x%02X", getSHT31Address());
    else                   strcpy(sht, "MISSING");
    Serial.printf("[STATUS] %-8s temp=%.2f C  hum=%.1f %%  weight=%.3f kg  "
                  "loss=%.1f%%  setpoint=%.1f C  pid=%.0f  sht=%s  hmi=%s  "
                  "mode=%s  rhProg=%u%%  rhStat=%s  zero=%u\n",
                  stateName(getDryerState()),
                  (float)CURRENT_TEMPERATURE,
                  CURRENT_HUMIDITY,
                  getWeightKg(),
                  getWaterLoss(),
                  TEMPERATURE_SETPOINT,
                  PID_OUTPUT,
                  sht,
                  hmiReachable ? "reachable" : "not seen",
                  getRhFallback() ? "RH_FALLBACK" : "LOADCELL",
                  (unsigned)getRhProgress(),
                  rhStatusName(getRhStatus()),
                  (unsigned)getLoadCellZeroStreak());
  }
}
