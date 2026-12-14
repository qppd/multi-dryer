// LOADCELL_CONFIG.h
// Multi Dryer Controller — remote HX711 load cell (Arduino Uno) over UART2.
//
// The HX711 driver, tare and calibration now live on a dedicated Arduino Uno
// (see src/latest/new/MultiDryerUno/MultiDryerUno.ino). This file is only a
// line-oriented client: it polls weight frames from the Uno, forwards
// tare/calibration requests, and caches the last sample.
//
// Wiring (ESP32 38-pin <-> Arduino Uno):
//   ESP32 GPIO17 (TX2) -> Uno D8 (SoftwareSerial RX)
//   ESP32 GPIO16 (RX2) <- Uno D7 (SoftwareSerial TX)   [5 V -> divider -> 3V3]
//   GND                <-> GND
//
// The rest of the controller keeps the same API as the old local HX711 driver:
//   initLoadCell(), updateLoadCell(), readLoadCell(), readLoadCellChecked(),
//   tareLoadCell(), calibrateLoadCell(), loadCellSerialTask(), ...
//
// Behaviour notes:
//   - updateLoadCell() must still be called every loop(): it services the UART
//     and issues a new "get-weight" request every LOADCELL_POLL_INTERVAL_MS.
//   - readLoadCell()/readLoadCellChecked() are cheap cache lookups. They only
//     return a value when a fresh frame arrived (LOADCELL_READY_TIMEOUT_MS).
//   - Tare/calibration are request/response and block for a few seconds. They
//     are only issued from the HMI (diagnostics) or the bench serial prompt,
//     never from the 1 Hz control tick.
//   - The Uno persists both the calibration factor and the tare offset in its
//     own EEPROM. The ESP32 additionally stores the offset in NVS as part of
//     the drying session, so a session restore re-applies the same zero point
//     even if the Uno was re-flashed or replaced.
//
// Bench serial commands (ESP32 USB, 115200 baud, "Newline" line ending):
//   HELP                show this list
//   TARE                zero the scale (empty platform)
//   CALIBRATE:<kg>      calibrate with a known weight, e.g. CALIBRATE:20.5
//   READ                print one reading
//   STATUS              link / factor / offset / current weight
//   FACTOR              print the active calibration factor (counts/gram)
//   FACTOR:<value>      set the Uno factor manually and save it
//   RESET_CAL           forget the stored calibration on the Uno
//   STREAM:ON|OFF       enable/disable periodic weight output
//   INTERVAL:<ms>       periodic output period, e.g. INTERVAL:500
//   UNO:<command>       forward a raw line to the Uno and print its reply
//
// NOTE: the serial TARE/CALIBRATE commands bypass the HMI's "session active"
// guard in espnow_link.h. Use them on the bench only, with no drying session
// running — taring mid-session would corrupt the water-loss reference.

#ifndef LOADCELL_CONFIG_H
#define LOADCELL_CONFIG_H

#include <Arduino.h>
#include <math.h>
#include "PINS_CONFIG.h"

// ── Uno link ─────────────────────────────────────────────────────────────────
#define LOADCELL_LINK_BAUD              9600
#define LOADCELL_POLL_INTERVAL_MS       150    // ~6.7 weighings/s (9600 baud)
#define LOADCELL_RESPONSE_TIMEOUT_MS    400    // retry sooner than this = lost frame
#define LOADCELL_READY_TIMEOUT_MS      1200    // older than this = no live sample
#define LOADCELL_HANDSHAKE_TIMEOUT_MS  5000    // Uno boot includes ~2 s HX711 settle
#define LOADCELL_TARE_TIMEOUT_MS      10000    // Uno tares for ~2 s, allow margin
#define LOADCELL_CAL_TIMEOUT_MS       15000    // refreshDataSet() + compute

// Hardware UART2 (pins from PINS_CONFIG.h)
#define LOADCELL_LINK Serial2

// Last filtered reading (kg) and millis() of the last new frame
float    loadCellKg         = 0.0f;
uint32_t loadCellLastDataMs = 0;

// Serial weight stream (bench diagnostics)
bool     loadCellStreamEnabled  = true;
uint32_t loadCellPrintIntervalMs = 1000;
uint32_t loadCellLastPrintMs     = 0;
String   loadCellCmdLine;

// ── Link / cache state ───────────────────────────────────────────────────────
static float    _loadCellFactor     = 0.0f;   // Uno counts/gram (display only)
static long     _loadCellTareOffset = 0;      // Uno HX711 offset-binary zero
static bool     _loadCellOffsetKnown = false;
static bool     _loadCellLinkUp     = false;  // answered ping
static bool     _loadCellLinkJustUp = false;
static bool     _loadCellBusy       = false;  // blocking request/response active
static bool     _loadCellNewSample  = false;
static bool     _awaitingWeight     = false;
static uint32_t _loadCellLastReqMs  = 0;
static uint32_t _loadCellLastPingMs = 0;
static String   _loadCellRxLine;

// Blocking-wait matcher state
static String _loadCellWaitToken;
static String _loadCellWaitValue;
static bool   _loadCellWaitMatched = false;
static bool   _loadCellWaitFailed  = false;

// Set only while UNO:<cmd> is streaming replies to the USB console
static bool _loadCellLogAllLines = false;

// ── Helpers ──────────────────────────────────────────────────────────────────
static bool loadCellLineIsFailure(const String& line) {
    return line.startsWith("ERROR:") ||
           line.startsWith("CALIBRATION:FAILED") ||
           line.startsWith("TARE:TIMEOUT") ||
           line.startsWith("CAL:FAILED") ||
           line.startsWith("OFFSET:FAILED");
}

static float loadCellParseFactor(const String& line, uint8_t prefixLen) {
    if (line.length() <= prefixLen) return 0.0f;
    float f = line.substring(prefixLen).toFloat();
    return isfinite(f) ? f : 0.0f;
}

// One complete line from the Uno.
static void loadCellHandleLine(String line) {
    line.trim();
    if (line.length() == 0) return;

    if (_loadCellLogAllLines) {
        Serial.printf("[UNO] %s\n", line.c_str());
    }

    if (line.startsWith("WEIGHT_KG:")) {
        float kg = line.substring(10).toFloat();
        if (isfinite(kg)) {
            loadCellKg         = kg;
            loadCellLastDataMs = millis();
            _loadCellNewSample = true;
        }
        _awaitingWeight = false;

    } else if (line.startsWith("CAL_FACTOR_LOADED:")) {
        _loadCellFactor = loadCellParseFactor(line, 18);

    } else if (line.startsWith("CAL_FACTOR_DEFAULT:")) {
        _loadCellFactor = loadCellParseFactor(line, 19);

    } else if (line.startsWith("CAL_FACTOR_SET:")) {
        _loadCellFactor = loadCellParseFactor(line, 15);

    } else if (line.startsWith("CAL_FACTOR:")) {
        _loadCellFactor = loadCellParseFactor(line, 11);

    } else if (line.startsWith("TARE_OFFSET_LOADED:")) {
        _loadCellTareOffset  = line.substring(19).toInt();
        _loadCellOffsetKnown = true;

    } else if (line.startsWith("TARE_OFFSET:")) {
        _loadCellTareOffset  = line.substring(12).toInt();
        _loadCellOffsetKnown = true;

    } else if (line == "PONG") {
        if (!_loadCellLinkUp) {
            _loadCellLinkUp     = true;
            _loadCellLinkJustUp = true;
            Serial.println(F("[LOADCELL] Uno link up (PONG)."));
        }

    } else if (line.startsWith("SYSTEM:READY")) {
        // Uno boot banner — harmless, keep the USB log tidy

    } else if (line.startsWith("ERROR:")) {
        // A rejected request (HX711 missing, calibration busy, ...). Release
        // the outstanding poll so the next get-weight is not delayed.
        _awaitingWeight = false;
    }

    // Resolve a blocking command wait (armed by loadCellCommandWait()).
    if (_loadCellWaitToken.length() > 0) {
        if (line.startsWith(_loadCellWaitToken)) {
            _loadCellWaitMatched = true;
            _loadCellWaitValue   = line.substring(_loadCellWaitToken.length());
            _loadCellWaitValue.trim();
        } else if (loadCellLineIsFailure(line)) {
            _loadCellWaitFailed = true;
            _loadCellWaitValue  = line;
        }
    }
}

static void loadCellPollSerial() {
    while (LOADCELL_LINK.available() > 0) {
        char c = (char)LOADCELL_LINK.read();
        if (c == '\n') {
            loadCellHandleLine(_loadCellRxLine);
            _loadCellRxLine = "";
        } else if (c != '\r') {
            if (_loadCellRxLine.length() < 96) {   // runaway guard
                _loadCellRxLine += c;
            }
        }
    }
}

static void loadCellFlushInput() {
    while (LOADCELL_LINK.available() > 0) LOADCELL_LINK.read();
    _loadCellRxLine = "";
    _awaitingWeight = false;
}

static void loadCellSend(const String& cmd) {
    LOADCELL_LINK.print(cmd);
    LOADCELL_LINK.print('\n');
}

// Send one command and block until `token` (or a failure line) arrives.
// Returns true on success; `valueOut` receives the text after the token.
static bool loadCellCommandWait(const String& cmd, const char* token,
                                uint32_t timeoutMs, String* valueOut = nullptr) {
    loadCellFlushInput();

    _loadCellWaitToken   = token;
    _loadCellWaitValue   = "";
    _loadCellWaitMatched = false;
    _loadCellWaitFailed  = false;
    _loadCellBusy        = true;

    loadCellSend(cmd);

    const uint32_t start = millis();
    while ((millis() - start) < timeoutMs) {
        loadCellPollSerial();
        if (_loadCellWaitMatched || _loadCellWaitFailed) break;
        delay(1);
    }

    const bool ok = _loadCellWaitMatched && !_loadCellWaitFailed;
    if (valueOut) *valueOut = _loadCellWaitValue;

    _loadCellWaitToken = "";
    _loadCellBusy      = false;
    return ok;
}

// Pull factor + tare offset from the Uno after a link (re)connect.
static void loadCellRequestInfo() {
    String value;
    if (loadCellCommandWait(F("factor:get"), "CAL_FACTOR:", 800, &value)) {
        Serial.printf("[LOADCELL] Uno factor %.6f counts/g\n", _loadCellFactor);
    } else {
        Serial.println(F("[LOADCELL] could not read factor from Uno"));
    }

    if (loadCellCommandWait(F("offset:get"), "TARE_OFFSET:", 800, &value)) {
        Serial.printf("[LOADCELL] Uno tare offset %ld\n", _loadCellTareOffset);
    } else {
        Serial.println(F("[LOADCELL] could not read tare offset from Uno"));
    }
}

// ── Lifecycle ────────────────────────────────────────────────────────────────
void initLoadCell() {
    Serial.printf("[LOADCELL] UART2 RX=%d TX=%d @%d baud (Arduino Uno)\n",
                  LOADCELL_UART_RX_PIN, LOADCELL_UART_TX_PIN, LOADCELL_LINK_BAUD);

    LOADCELL_LINK.begin(LOADCELL_LINK_BAUD, SERIAL_8N1,
                        LOADCELL_UART_RX_PIN, LOADCELL_UART_TX_PIN);
    delay(100);

    // The Uno blocks ~2 s in LoadCell.start() while the HX711 settles, so ping
    // with retries instead of a single short timeout.
    bool up = false;
    const uint32_t start = millis();
    while ((millis() - start) < LOADCELL_HANDSHAKE_TIMEOUT_MS) {
        if (loadCellCommandWait(F("ping"), "PONG", 400)) {
            up = true;
            break;
        }
        delay(150);
    }

    _loadCellLinkUp = up;

    if (up) {
        Serial.println(F("[LOADCELL] Arduino Uno link ready."));
        _loadCellLinkJustUp = false;
        loadCellRequestInfo();
    } else {
        Serial.println(F("[LOADCELL] WARNING: no PONG from the Uno."));
        Serial.println(F("[LOADCELL]   Weight polling continues; tare/calibrate"));
        Serial.println(F("[LOADCELL]   need MultiDryerUno flashed on the Uno."));
    }

    // Prime the cache so the first HMI status packet is not 0 kg.
    loadCellCommandWait(F("get-weight"), "WEIGHT_KG:", 800);

    if (loadCellLastDataMs != 0) {
        Serial.printf("[LOADCELL] first reading %.3f kg\n", loadCellKg);
    } else {
        Serial.println(F("[LOADCELL] WARNING: no weight frame received yet."));
        Serial.println(F("[LOADCELL]   ESP32 GPIO16 <- Uno D7 (divider), GPIO17 -> D8, GND-GND"));
    }

    loadCellLastPrintMs = millis();
}

// ── Polling / loop service ───────────────────────────────────────────────────
static void loadCellServicePoll() {
    if (_loadCellBusy) return;

    const uint32_t now = millis();

    // Recover a link that was not up at boot (Uno flashed/reset later).
    if (!_loadCellLinkUp && (now - _loadCellLastPingMs) >= 1000UL) {
        _loadCellLastPingMs = now;
        loadCellSend(F("ping"));
    }

    if (_loadCellLinkJustUp) {
        _loadCellLinkJustUp = false;
        loadCellRequestInfo();
    }

    // One outstanding get-weight at a time. A missing reply is retried after
    // LOADCELL_RESPONSE_TIMEOUT_MS, otherwise frames are requested at the
    // normal poll interval.
    const bool due = ((now - _loadCellLastReqMs) >= LOADCELL_POLL_INTERVAL_MS) &&
                     (!_awaitingWeight ||
                      (now - _loadCellLastReqMs) >= LOADCELL_RESPONSE_TIMEOUT_MS);

    if (due) {
        _loadCellLastReqMs = now;
        _awaitingWeight    = true;
        loadCellSend(F("get-weight"));
    }
}

// Call from loop() as often as possible. Returns true when a new weight frame
// arrived since the previous call (used by startDrying()'s sample loop).
bool updateLoadCell() {
    _loadCellNewSample = false;

    loadCellPollSerial();

    if (!_loadCellBusy) {
        loadCellServicePoll();
    }

    return _loadCellNewSample;
}

// True while fresh frames keep arriving from the Uno
bool loadCellReady() {
    return (loadCellLastDataMs != 0) &&
           ((millis() - loadCellLastDataMs) < LOADCELL_READY_TIMEOUT_MS);
}

bool loadCellLinkUp() {
    return _loadCellLinkUp;
}

// Returns weight in KG. 0 when the link is stale; negative noise clamped.
float readLoadCell() {
    if (!loadCellReady()) return 0.0f;
    float kg = loadCellKg;
    if (!isfinite(kg)) return 0.0f;
    if (kg < 0.0f) kg = 0.0f;
    return kg;
}

// Checked read for the state machine: true only for a fresh, finite frame.
bool readLoadCellChecked(float& kg) {
    if (!loadCellReady()) return false;
    float v = loadCellKg;
    if (!isfinite(v)) return false;
    if (v < 0.0f) v = 0.0f;
    kg = v;
    return true;
}

// ── Calibration / tare / session offset ──────────────────────────────────────
float getCalibrationFactor() {
    return _loadCellFactor;
}

// The Uno owns the tare offset, but the drying session mirrors it in NVS.
bool loadCellOffsetKnown() {
    return _loadCellOffsetKnown;
}

long loadCellGetOffset() {
    return _loadCellTareOffset;
}

void loadCellSetOffset(long offset) {
    if (!loadCellReady()) {
        Serial.println(F("[LOADCELL] offset restore skipped — Uno link not ready"));
        return;
    }

    const String cmd = "offset:set:" + String(offset);
    if (!loadCellCommandWait(cmd, "OFFSET:OK", 900)) {
        Serial.printf("[LOADCELL] failed to restore tare offset %ld\n", offset);
        return;
    }

    _loadCellTareOffset  = offset;
    _loadCellOffsetKnown = true;

    // Refresh the cached reading with the new zero point.
    loadCellCommandWait(F("get-weight"), "WEIGHT_KG:", 800);
    Serial.printf("[LOADCELL] tare offset restored: %ld\n", offset);
}

void tareLoadCell() {
    if (!loadCellReady()) {
        Serial.println(F("[LOADCELL] Uno link not ready - tare aborted."));
        return;
    }

    Serial.print(F("Taring (Uno)... "));
    String value;
    if (!loadCellCommandWait(F("tare"), "TARE:OK", LOADCELL_TARE_TIMEOUT_MS, &value)) {
        Serial.printf("FAILED (%s)\n", value.length() ? value.c_str() : "timeout");
        Serial.println(F("  Check the Uno link and the HX711 wiring."));
        return;
    }

    // Sync the offset (the Uno also sent it right after TARE:OK) and weight.
    String offsetValue;
    if (loadCellCommandWait(F("offset:get"), "TARE_OFFSET:", 800, &offsetValue)) {
        _loadCellTareOffset  = offsetValue.toInt();
        _loadCellOffsetKnown = true;
    }
    loadCellCommandWait(F("get-weight"), "WEIGHT_KG:", 800);

    Serial.printf("OK. Offset = %ld. Place known weight, then send CALIBRATE:<kg>.\n",
                  _loadCellTareOffset);
}

void setCalibrationFactor(float factor) {
    if (!isfinite(factor) || fabsf(factor) < 1e-6f || fabsf(factor) > 1e9f) {
        Serial.println(F("Invalid factor (must be finite and non-zero)."));
        return;
    }

    const String cmd = "factor:" + String(factor, 6);
    String value;
    if (!loadCellCommandWait(cmd, "CAL_FACTOR_SET:", 900, &value)) {
        Serial.println(F("Failed to set the factor on the Uno."));
        return;
    }
    Serial.printf("Factor set and saved on the Uno: %.6f counts/g\n", _loadCellFactor);
}

void clearCalibration() {
    if (!loadCellCommandWait(F("reset-cal"), "CAL_FACTOR:", 900)) {
        Serial.println(F("Failed to reset calibration on the Uno."));
        return;
    }
    Serial.printf("Stored calibration cleared. Default factor active on the Uno: %.6f\n",
                  _loadCellFactor);
}

// Run calibration against a known weight in KG.
// Step 1: TARE (empty scale)  — from the HMI or the bench prompt
// Step 2: place known weight
// Step 3: CALIBRATE:<kg>
// The Uno computes and persists the factor; this side only forwards it.
void calibrateLoadCell(float known_kg) {
    if (!(known_kg > 0.0f)) {
        Serial.println(F("Calibration weight must be greater than 0."));
        return;
    }
    if (!loadCellReady()) {
        Serial.println(F("Uno link not ready - calibration aborted."));
        return;
    }

    const long grams = (long)lroundf(known_kg * 1000.0f);
    if (grams <= 0) {
        Serial.println(F("Calibration weight too small."));
        return;
    }

    Serial.printf("Calibrating %.3f kg (%ld g) on the Uno...\n", known_kg, grams);

    const String cmd = "calibrate:" + String(grams);
    String value;
    if (!loadCellCommandWait(cmd, "CALIBRATION:COMPLETE",
                             LOADCELL_CAL_TIMEOUT_MS, &value)) {
        Serial.printf("Calibration FAILED (%s)\n",
                      value.length() ? value.c_str() : "timeout");
        Serial.println(F("  Check that the weight is on the platform and the HX711 is wired."));
        return;
    }

    loadCellCommandWait(F("get-weight"), "WEIGHT_KG:", 800);

    Serial.println(F("--- Calibration complete (stored on the Uno) ---"));
    Serial.printf("Calibration factor: %.6f counts/g\n", _loadCellFactor);
    Serial.printf("Reading now       : %.3f kg\n", readLoadCell());
}

// ── Bench serial interface ───────────────────────────────────────────────────
void loadCellPrintWeight() {
    if (!loadCellReady()) {
        Serial.println(F("No fresh weight - Uno link not ready."));
        return;
    }
    float kg = readLoadCell();
    Serial.printf("W: %.3f kg  (%.0f g)\n", kg, kg * 1000.0f);
}

void loadCellPrintStatus() {
    Serial.println(F("--- LOAD CELL STATUS (remote Arduino Uno) ---"));
    Serial.printf("Uno link          : %s\n", _loadCellLinkUp ? "UP" : "NO PING");
    Serial.printf("Uno replies       : %s\n", loadCellReady() ? "yes" : "no");
    Serial.printf("Calibration factor: %.6f counts/g\n", _loadCellFactor);
    Serial.printf("Tare offset       : %ld%s\n", _loadCellTareOffset,
                  _loadCellOffsetKnown ? "" : " (unknown)");
    if (loadCellLastDataMs != 0) {
        Serial.printf("Last frame        : %lu ms ago\n",
                      (unsigned long)(millis() - loadCellLastDataMs));
    }
    if (loadCellReady()) {
        Serial.printf("Weight (raw)      : %.3f kg\n", loadCellKg);
        Serial.printf("Weight (clamped)  : %.3f kg\n", readLoadCell());
    }
    Serial.printf("Stream            : %s\n", loadCellStreamEnabled ? "ON" : "OFF");
    Serial.printf("Interval          : %lu ms\n", (unsigned long)loadCellPrintIntervalMs);
    Serial.println(F("--------------------------------------------"));
}

void loadCellPrintHelp() {
    Serial.println();
    Serial.println(F("=== Load Cell (remote Arduino Uno) — command list ==="));
    Serial.println(F("  HELP                 this list"));
    Serial.println(F("  TARE                 zero with an empty platform"));
    Serial.println(F("  CALIBRATE:<kg>       calibrate with a known weight"));
    Serial.println(F("  READ                 print one reading"));
    Serial.println(F("  STATUS               link / factor / weight"));
    Serial.println(F("  FACTOR               show the active factor (counts/g)"));
    Serial.println(F("  FACTOR:<value>       set factor manually and save on the Uno"));
    Serial.println(F("  RESET_CAL            clear stored calibration on the Uno"));
    Serial.println(F("  STREAM:ON | OFF      periodic weight output"));
    Serial.println(F("  INTERVAL:<ms>        periodic output period"));
    Serial.println(F("  UNO:<command>        send a raw line to the Uno"));
    Serial.println(F("====================================================="));
    Serial.println();
}

// Bench-only passthrough: send a raw protocol line and dump the replies.
static void loadCellPassThrough(String cmd) {
    cmd.trim();
    if (cmd.length() == 0) {
        Serial.println(F("Usage: UNO:<command>   e.g. UNO:status"));
        return;
    }

    loadCellFlushInput();
    _loadCellLogAllLines = true;
    loadCellSend(cmd);

    const uint32_t start = millis();
    while ((millis() - start) < 800UL) {
        loadCellPollSerial();
        delay(1);
    }
    _loadCellLogAllLines = false;
}

void loadCellHandleCommand(String line) {
    line.trim();
    if (line.length() == 0) return;

    Serial.printf("[CMD] %s\n", line.c_str());

    if (line.equalsIgnoreCase("HELP")) {
        loadCellPrintHelp();

    } else if (line.equalsIgnoreCase("TARE")) {
        tareLoadCell();

    } else if (line.startsWith(F("CALIBRATE:"))) {
        float kg = line.substring(10).toFloat();
        if (!(kg > 0.0f)) {
            Serial.println(F("Invalid weight. Usage: CALIBRATE:<kg>  (e.g. CALIBRATE:20.5)"));
            return;
        }
        calibrateLoadCell(kg);

    } else if (line.equalsIgnoreCase("READ") || line.equalsIgnoreCase("LOADCELL:READ")) {
        loadCellPrintWeight();

    } else if (line.equalsIgnoreCase("STATUS") || line.equalsIgnoreCase("STATUS?")) {
        loadCellPrintStatus();

    } else if (line.equalsIgnoreCase("FACTOR")) {
        Serial.printf("Calibration factor: %.6f counts/g\n", getCalibrationFactor());

    } else if (line.startsWith(F("FACTOR:"))) {
        float f = line.substring(7).toFloat();
        setCalibrationFactor(f);

    } else if (line.equalsIgnoreCase("RESET_CAL")) {
        clearCalibration();

    } else if (line.startsWith(F("STREAM:"))) {
        String arg = line.substring(7);
        arg.trim();
        if (arg.equalsIgnoreCase("ON") || arg == "1") {
            loadCellStreamEnabled = true;
            Serial.println(F("Stream ON."));
        } else if (arg.equalsIgnoreCase("OFF") || arg == "0") {
            loadCellStreamEnabled = false;
            Serial.println(F("Stream OFF."));
        } else {
            Serial.println(F("Usage: STREAM:ON  or  STREAM:OFF"));
        }

    } else if (line.startsWith(F("INTERVAL:"))) {
        long ms = line.substring(9).toInt();
        if (ms < 100) {
            Serial.println(F("Interval too small. Minimum 100 ms."));
            return;
        }
        loadCellPrintIntervalMs = (uint32_t)ms;
        Serial.printf("Interval set to %lu ms.\n", (unsigned long)loadCellPrintIntervalMs);

    } else if (line.startsWith(F("UNO:"))) {
        loadCellPassThrough(line.substring(4));

    } else {
        Serial.printf("Unknown command: %s\n", line.c_str());
        Serial.println(F("Send HELP for the command list."));
    }
}

void loadCellReadSerial() {
    while (Serial.available() > 0) {
        char c = (char)Serial.read();
        if (c == '\n') {
            loadCellHandleCommand(loadCellCmdLine);
            loadCellCmdLine = "";
        } else if (c != '\r') {
            if (loadCellCmdLine.length() < 64) loadCellCmdLine += c;   // runaway guard
        }
    }
}

void loadCellUpdateStream() {
    if (!loadCellStreamEnabled) return;
    uint32_t now = millis();
    if (now - loadCellLastPrintMs >= loadCellPrintIntervalMs) {
        loadCellLastPrintMs = now;
        loadCellPrintWeight();
    }
}

// Call every loop(): parses bench commands + prints the optional weight stream.
void loadCellSerialTask() {
    loadCellReadSerial();
    loadCellUpdateStream();
}

#endif // LOADCELL_CONFIG_H
