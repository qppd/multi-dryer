// MultiDryerUno.ino
// Arduino Uno — HX711 load cell reader / calibration node for the
// Multi Dryer controller (ESP32).
//
// Derived from the tested references/SerialCommUnotoEsp32/SerialCommUnotoEsp32
// sketch. The load-cell work (HX711 polling, tare, calibration, EEPROM
// persistence) lives here now; the ESP32 only asks for a weight over UART.
//
// ── Wiring ────────────────────────────────────────────────────────────────────
//   HX711 DT  -> Uno D4
//   HX711 SCK -> Uno D5
//   HX711 VCC -> 5V, HX711 GND -> GND
//
//   ESP32 GPIO17 (TX2) -> Uno D8 (SoftwareSerial RX)
//   ESP32 GPIO16 (RX2) <- Uno D7 (SoftwareSerial TX)
//   GND <-> GND (common ground is required)
//
//   The Uno's 5 V TX line MUST be divided down before it reaches the ESP32:
//   D7 --[1k]--+--[2k]-- GND,  tap = ESP32 GPIO16 (~3.3 V).
//
// ── Serial protocol (9600 8N1, newline terminated) ────────────────────────────
// ESP32 -> Uno                       Uno -> ESP32
//   ping                               PONG
//   get-weight                         WEIGHT_KG:<kg>       (3 decimals)
//   tare                               TARE:STARTED, TARE:OK, TARE_OFFSET:<n>
//                                      (or TARE:TIMEOUT / ERROR:...)
//   calibrate:<grams>                  CALIBRATION:CALCULATING,
//                                      CALIBRATION:SUCCESS, CAL_FACTOR:<f>,
//                                      EEPROM:SAVED, CALIBRATION:COMPLETE
//                                      (or CALIBRATION:FAILED / ERROR:...)
//   cal-weight                         interactive calibration (kept from the
//                                      reference sketch): remove weight -> tared
//                                      -> place known weight -> send grams
//   factor:get                         CAL_FACTOR:<f>
//   factor:<f>                         CAL_FACTOR_SET:<f>
//   offset:get                         TARE_OFFSET:<n>
//   offset:set:<n>                     OFFSET:OK
//   reset-cal                          CAL:RESET, CAL_FACTOR:<default>
//   status                             STATUS:<key>:<value> ... STATUS:END
//   help                               HELP:...
//
// The same responses are echoed to the Uno USB serial monitor (115200) for
// bench work, exactly like the reference sketch.

#include <SoftwareSerial.h>
#include <HX711_ADC.h>
#include <EEPROM.h>
#include <math.h>
#include <stdlib.h>

// =====================================
// SERIAL LINK TO THE ESP32
// =====================================
#define ESP32_RX 8
#define ESP32_TX 7
#define LINK_BAUD 9600

SoftwareSerial esp32Serial(ESP32_RX, ESP32_TX);

// =====================================
// HX711 LOAD CELL
// =====================================
const int HX711_dout = 4;
const int HX711_sck  = 5;

HX711_ADC LoadCell(HX711_dout, HX711_sck);

// =====================================
// EEPROM LAYOUT
// =====================================
// Address 0 is kept byte-compatible with the reference sketch: a single
// float holding the calibration factor (counts per GRAM).
const int CAL_EEPROM_ADDR = 0;

// Tare offset is a separate, magic-tagged record so a board that only has the
// reference sketch's calibration in EEPROM still starts up cleanly.
const int      TARE_EEPROM_ADDR  = 16;
const uint32_t TARE_EEPROM_MAGIC = 0x4D445431UL;   // "MDT1"

// =====================================
// CALIBRATION
// =====================================
// The Multi Dryer controller historically used -10697.956054 counts/kg for its
// 200 kg cell. This sketch works in GRAMS, so the equivalent fallback factor is
// counts/g. It is only used until the scale is calibrated (CALIBRATE:<kg> on
// the HMI, or `calibrate:<grams>` on the bench). Negative factors are legal:
// they mean the cell is wired with A+/A- reversed.
#define DEFAULT_CAL_FACTOR  (-10697.956054f / 1000.0f)

#define STABILIZING_MS      2000UL   // HX711 warm-up before the first samples
#define TARE_TIMEOUT_MS     6000UL   // max time to wait for a tare to finish

// =====================================
// STATE
// =====================================
bool hx711OK = false;

enum CalibrationState {
  CAL_IDLE,
  CAL_TARE_ONLY,    // `tare` from the ESP32
  CAL_WAIT_TARE,    // `cal-weight`, waiting for the tare to complete
  CAL_WAIT_MASS     // `cal-weight`, waiting for the known mass in grams
};

CalibrationState calState = CAL_IDLE;
unsigned long    calStartedMs = 0;

String esp32Input = "";

// =====================================
// SEND MESSAGE TO ESP32 AND USB MONITOR
// =====================================
// Two overloads so the high-rate weight frames can be sent from a fixed char
// buffer without creating a temporary String on the Uno's 2 KB heap.
void sendMessage(const char* message) {
  esp32Serial.println(message);
  Serial.println(message);
}

void sendMessage(const __FlashStringHelper* message) {
  esp32Serial.println(message);
  Serial.println(message);
}

void sendMessage(const String& message) {
  esp32Serial.println(message);
  Serial.println(message);
}

// =====================================
// CALIBRATION FACTOR VALIDITY
// =====================================
static bool factorValid(float factor) {
  return isfinite(factor) &&
         fabsf(factor) > 1e-6f &&
         fabsf(factor) < 1e9f;
}

// =====================================
// TARE OFFSET PERSISTENCE
// =====================================
void saveTareOffset() {
  int32_t offset = (int32_t)LoadCell.getTareOffset();
  EEPROM.put(TARE_EEPROM_ADDR, TARE_EEPROM_MAGIC);
  EEPROM.put(TARE_EEPROM_ADDR + sizeof(uint32_t), offset);
}

bool restoreTareOffset() {
  uint32_t magic = 0;
  EEPROM.get(TARE_EEPROM_ADDR, magic);
  if (magic != TARE_EEPROM_MAGIC) return false;

  int32_t offset = 0;
  EEPROM.get(TARE_EEPROM_ADDR + sizeof(uint32_t), offset);
  LoadCell.setTareOffset((long)offset);
  return true;
}

// =====================================
// WEIGHT OUTPUT
// =====================================
static void sendWeight() {
  if (!hx711OK) {
    sendMessage("ERROR:HX711_NOT_READY");
    return;
  }

  float grams = LoadCell.getData();
  if (!isfinite(grams)) {
    sendMessage("ERROR:INVALID_READING");
    return;
  }

  // Fixed buffer (no String allocation): "WEIGHT_KG:<sign><kg>.<grams>"
  long g = lroundf(grams);
  long a = labs(g);
  char buf[28];
  snprintf(buf, sizeof(buf), "WEIGHT_KG:%s%ld.%03ld",
           (g < 0) ? "-" : "", a / 1000, a % 1000);
  sendMessage(buf);
}

// =====================================
// RUN A CALIBRATION AGAINST A KNOWN MASS (GRAMS)
// =====================================
static void runCalibration(float knownMassGrams) {
  if (!hx711OK) {
    sendMessage(F("ERROR:HX711_NOT_READY"));
    sendMessage(F("CALIBRATION:FAILED"));
    return;
  }

  if (!(knownMassGrams > 0.0f)) {
    sendMessage(F("ERROR:INVALID_MASS"));
    sendMessage(F("CALIBRATION:FAILED"));
    return;
  }

  sendMessage(F("CALIBRATION:CALCULATING"));

  // Keep the old factor so a bad reading can be rolled back.
  float oldFactor = LoadCell.getCalFactor();

  LoadCell.refreshDataSet();                          // bounded by the library
  float newFactor = LoadCell.getNewCalibration(knownMassGrams);

  if (!factorValid(newFactor)) {
    LoadCell.setCalFactor(oldFactor);
    sendMessage(F("ERROR:NO_LOAD_DETECTED"));
    sendMessage(F("CALIBRATION:FAILED"));
    return;
  }

  LoadCell.setCalFactor(newFactor);
  EEPROM.put(CAL_EEPROM_ADDR, newFactor);

  sendMessage(F("CALIBRATION:SUCCESS"));
  sendMessage("CAL_FACTOR:" + String(newFactor, 5));
  sendMessage(F("EEPROM:SAVED"));
  sendMessage(F("CALIBRATION:COMPLETE"));
}

// =====================================
// STATUS
// =====================================
static void sendStatus() {
  sendMessage("STATUS:HX711:" + String(hx711OK ? 1 : 0));
  sendMessage("STATUS:FACTOR:" + String(LoadCell.getCalFactor(), 5));
  sendMessage("STATUS:OFFSET:" + String((long)LoadCell.getTareOffset()));
  if (hx711OK) {
    sendMessage("STATUS:WEIGHT_KG:" +
                String(LoadCell.getData() / 1000.0f, 3));
  }
  sendMessage("STATUS:SP:" + String(LoadCell.getSPS(), 1));
  sendMessage(F("STATUS:END"));
}

// =====================================
// READ SERIAL COMMAND
// =====================================
void processCommand(const String& command) {
  if (command.length() == 0) return;

  Serial.print(F("ESP32 Command: "));
  Serial.println(command);

  // ---------------------------------
  // LINK CHECK
  // ---------------------------------
  if (command.equalsIgnoreCase("ping")) {
    sendMessage(F("PONG"));
    return;
  }

  if (command.equalsIgnoreCase("help")) {
    sendMessage(F("HELP:ping get-weight tare cal-weight calibrate:<g>"));
    sendMessage(F("HELP:factor:get factor:<f> offset:get offset:set:<n> reset-cal status"));
    return;
  }

  // ---------------------------------
  // REQUEST WEIGHT IN KG
  // ---------------------------------
  if (command.equalsIgnoreCase("get-weight")) {
    if (calState != CAL_IDLE) {
      sendMessage(F("ERROR:CALIBRATION_IN_PROGRESS"));
      return;
    }
    sendWeight();
    return;
  }

  // ---------------------------------
  // TARE ONLY
  // ---------------------------------
  if (command.equalsIgnoreCase("tare")) {
    if (!hx711OK) {
      sendMessage(F("ERROR:HX711_NOT_READY"));
      sendMessage(F("TARE:TIMEOUT"));
      return;
    }
    if (calState != CAL_IDLE) {
      sendMessage(F("ERROR:CALIBRATION_IN_PROGRESS"));
      return;
    }

    LoadCell.tareNoDelay();
    calState     = CAL_TARE_ONLY;
    calStartedMs = millis();
    sendMessage(F("TARE:STARTED"));
    return;
  }

  // ---------------------------------
  // INTERACTIVE CALIBRATION (reference flow)
  // ---------------------------------
  if (command.equalsIgnoreCase("cal-weight")) {
    if (!hx711OK) {
      sendMessage(F("ERROR:HX711_NOT_READY"));
      sendMessage(F("CALIBRATION:FAILED"));
      return;
    }
    if (calState != CAL_IDLE) {
      sendMessage(F("ERROR:CALIBRATION_ALREADY_RUNNING"));
      return;
    }

    sendMessage(F("CALIBRATION:STARTED"));
    sendMessage(F("CALIBRATION:REMOVE_ALL_WEIGHT"));

    calState     = CAL_WAIT_TARE;
    calStartedMs = millis();
    LoadCell.tareNoDelay();
    return;
  }

  // ---------------------------------
  // DIRECT CALIBRATION WITH KNOWN MASS IN GRAMS
  // ---------------------------------
  if (command.startsWith("calibrate:")) {
    if (calState != CAL_IDLE) {
      sendMessage(F("ERROR:CALIBRATION_IN_PROGRESS"));
      sendMessage(F("CALIBRATION:FAILED"));
      return;
    }
    runCalibration(command.substring(10).toFloat());
    return;
  }

  // ---------------------------------
  // CALIBRATION FACTOR
  // ---------------------------------
  if (command.equalsIgnoreCase("factor:get")) {
    sendMessage("CAL_FACTOR:" + String(LoadCell.getCalFactor(), 5));
    return;
  }

  if (command.startsWith("factor:")) {
    float f = command.substring(7).toFloat();
    if (!factorValid(f)) {
      sendMessage(F("ERROR:INVALID_FACTOR"));
      return;
    }
    LoadCell.setCalFactor(f);
    EEPROM.put(CAL_EEPROM_ADDR, f);
    sendMessage("CAL_FACTOR_SET:" + String(f, 5));
    return;
  }

  if (command.equalsIgnoreCase("reset-cal")) {
    LoadCell.setCalFactor(DEFAULT_CAL_FACTOR);
    EEPROM.put(CAL_EEPROM_ADDR, DEFAULT_CAL_FACTOR);
    sendMessage(F("CAL:RESET"));
    sendMessage("CAL_FACTOR:" + String(DEFAULT_CAL_FACTOR, 5));
    return;
  }

  // ---------------------------------
  // TARE OFFSET (used by session restore)
  // ---------------------------------
  if (command.equalsIgnoreCase("offset:get")) {
    sendMessage("TARE_OFFSET:" + String((long)LoadCell.getTareOffset()));
    return;
  }

  if (command.startsWith("offset:set:")) {
    long offset = command.substring(11).toInt();
    LoadCell.setTareOffset(offset);
    saveTareOffset();
    sendMessage(F("OFFSET:OK"));
    sendMessage("TARE_OFFSET:" + String(offset));
    return;
  }

  // ---------------------------------
  // STATUS
  // ---------------------------------
  if (command.equalsIgnoreCase("status")) {
    sendStatus();
    return;
  }

  // ---------------------------------
  // RECEIVE KNOWN MASS IN GRAMS (cal-weight)
  // ---------------------------------
  if (calState == CAL_WAIT_MASS) {
    char first = command.charAt(0);
    if (first == '-' || first == '+' || first == '.' ||
        (first >= '0' && first <= '9')) {
      runCalibration(command.toFloat());
      calState = CAL_IDLE;
      return;
    }
  }

  sendMessage(F("ERROR:UNKNOWN_COMMAND"));
}

// =====================================
// SERIAL INPUT HANDLER
// =====================================
void readESP32Serial() {
  while (esp32Serial.available()) {
    char incoming = esp32Serial.read();

    if (incoming == '\n') {
      esp32Input.trim();
      processCommand(esp32Input);
      esp32Input = "";
    } else if (incoming != '\r') {
      if (esp32Input.length() < 40) {
        esp32Input += incoming;
      }
    }
  }
}

// =====================================
// CALIBRATION / TARE COMPLETION
// =====================================
void serviceCalibration() {
  if (calState != CAL_TARE_ONLY && calState != CAL_WAIT_TARE) return;

  if (LoadCell.getTareStatus()) {
    saveTareOffset();

    if (calState == CAL_TARE_ONLY) {
      sendMessage(F("TARE:OK"));
      sendMessage("TARE_OFFSET:" +
                  String((long)LoadCell.getTareOffset()));
      calState = CAL_IDLE;
    } else {
      sendMessage(F("CALIBRATION:TARE_COMPLETE"));
      sendMessage(F("CALIBRATION:PLACE_KNOWN_WEIGHT"));
      sendMessage(F("CALIBRATION:SEND_MASS_IN_GRAMS"));
      calState     = CAL_WAIT_MASS;
      calStartedMs = millis();
    }
    return;
  }

  if ((millis() - calStartedMs) > TARE_TIMEOUT_MS) {
    sendMessage(F("TARE:TIMEOUT"));
    if (calState == CAL_WAIT_TARE) {
      sendMessage(F("CALIBRATION:FAILED"));
    }
    calState = CAL_IDLE;
  }
}

// =====================================
// SETUP
// =====================================
void setup() {
  Serial.begin(115200);
  esp32Serial.begin(LINK_BAUD);

  Serial.println();
  Serial.println(F("================================"));
  Serial.println(F("MULTI DRYER LOAD CELL CONTROLLER"));
  Serial.println(F("Arduino Uno + HX711"));
  Serial.println(F("================================"));

  LoadCell.begin();

  // Tare at startup (reference behaviour) so weight is usable even before the
  // first ESP32 tare command. A saved offset is re-applied below and takes
  // precedence, which keeps the zero reference stable across Uno reboots.
  LoadCell.start(STABILIZING_MS, true);

  if (LoadCell.getTareTimeoutFlag() || LoadCell.getSignalTimeoutFlag()) {
    hx711OK = false;
    sendMessage(F("ERROR:HX711_TIMEOUT"));
    Serial.println(F("WARNING: HX711 not responding - check wiring."));
  } else {
    hx711OK = true;
    Serial.printf("HX711 ready: %.1f SPS, %.2f ms/conversion\n",
                  LoadCell.getSPS(), LoadCell.getConversionTime());
  }

  // Restore the saved zero reference. The startup tare above still happens so
  // the HX711 is fully settled, but the persisted offset wins.
  if (restoreTareOffset()) {
    sendMessage("TARE_OFFSET_LOADED:" +
                String((long)LoadCell.getTareOffset()));
  }

  // Load the saved calibration factor. Negative factors are valid.
  float savedCalibration = 0.0f;
  EEPROM.get(CAL_EEPROM_ADDR, savedCalibration);

  if (factorValid(savedCalibration)) {
    LoadCell.setCalFactor(savedCalibration);
    sendMessage("CAL_FACTOR_LOADED:" +
                String(savedCalibration, 5));
  } else {
    LoadCell.setCalFactor(DEFAULT_CAL_FACTOR);
    sendMessage("CAL_FACTOR_DEFAULT:" +
                String(DEFAULT_CAL_FACTOR, 5));
  }

  sendMessage(F("SYSTEM:READY"));
}

// =====================================
// MAIN LOOP
// =====================================
void loop() {
  // Continuously update HX711 (one conversion per pass)
  if (hx711OK) {
    LoadCell.update();
  }

  // Process ESP32 commands
  readESP32Serial();

  // Finish an in-progress tare / interactive calibration
  serviceCalibration();
}
