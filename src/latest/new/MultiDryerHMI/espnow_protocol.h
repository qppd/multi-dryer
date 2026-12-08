// espnow_protocol.h
// Multi Dryer — Shared ESP-Now binary protocol
//
// Ported verbatim from references/HMIDisplay/espnow_protocol.h
// (the HMI side uses this same header — keep it byte-identical).
//
// Controller (ESP32 38-pin) <-- ESP-Now --> HMIDisplay (ESP32-S3)
//
// Packet types:
//   0x01  EspNowStatusPacket  — Controller → HMI  (SHT31 + load cell data)
//   0x02  EspNowCmdPacket     — HMI → Controller  (control commands)
//
// Both ESP32 variants are little-endian Xtensa.
// Packed structs are binary-compatible between the two.
//
// ── MAC Setup ──────────────────────────────────────────────────────────────────
// Each device prints its own MAC on Serial at boot. Update the peer MAC in the
// OTHER device's firmware to match.
//
//   espnow_link.h (controller): HMI_PEER_MAC        {0xXX,…} ← paste HMI MAC here
//   serial_protocol.cpp (HMI) : CONTROLLER_PEER_MAC {0xXX,…} ← paste Controller MAC here
//
// ── ESP-Now channel ────────────────────────────────────────────────────────────
// Both devices must use the same Wi-Fi channel (default 1).
// Change ESPNOW_WIFI_CHANNEL if your network uses a different channel.

#ifndef ESPNOW_PROTOCOL_H
#define ESPNOW_PROTOCOL_H

#include <stdint.h>

// ── Wi-Fi channel ──────────────────────────────────────────────────────────────
#define ESPNOW_WIFI_CHANNEL  1

// ── Packet type IDs ───────────────────────────────────────────────────────────
#define ESPNOW_PKT_STATUS    0x01
#define ESPNOW_PKT_CMD       0x02

// ── Command type IDs (HMI → Controller) ──────────────────────────────────────
#define CMD_SET_TEMPERATURE  0x01   // value = target °C
#define CMD_START_DRYING     0x02   // no value
#define CMD_STOP_DRYING      0x03   // no value
#define CMD_PAUSE_DRYING     0x04   // no value
#define CMD_RESUME_DRYING    0x05   // no value
#define CMD_HEATER_ON        0x10   // no value
#define CMD_HEATER_OFF       0x11   // no value
#define CMD_FAN_ON           0x12   // no value
#define CMD_FAN_OFF          0x13   // no value
#define CMD_EXHAUST_ON       0x14   // no value
#define CMD_EXHAUST_OFF      0x15   // no value
#define CMD_PID_START        0x20   // no value (alias START_DRYING)
#define CMD_PID_STOP         0x21   // no value (alias STOP_DRYING)
#define CMD_SET_WATER_LOSS   0x22   // value = target %
#define CMD_STATUS_REQUEST   0x30   // no value (force immediate poll)
#define CMD_TARE_SCALE       0x40   // no value
#define CMD_CALIBRATE_SCALE  0x41   // value = known weight kg
#define CMD_SENSOR_TEST      0x50   // no value (trigger SHT31+LOADCELL read)

// ── Dryer state values ────────────────────────────────────────────────────────
#define DSTATE_IDLE      0
#define DSTATE_DRYING    1
#define DSTATE_COMPLETE  2
#define DSTATE_PAUSED    3

// ── Status flags (EspNowStatusPacket.flags) ───────────────────────────────────
#define FLAG_HEATER  0x01
#define FLAG_FAN     0x02
#define FLAG_EXHAUST 0x04
#define FLAG_PID     0x08
#define FLAG_SHT31   0x10
#define FLAG_LOADCELL_FAULT 0x20   // no usable weight; auto-complete blocked
#define FLAG_START_BLOCKED  0x40   // last START_DRYING was rejected
#define FLAG_RH_FALLBACK    0x80   // load cell failed; RH-based estimates are active

// ── Calculation mode (EspNowStatusPacket.calcMode) ───────────────────────────
#define CALC_MODE_LOADCELL    0     // water loss/EDT from the HX711 load cell
#define CALC_MODE_RH_FALLBACK 1     // water loss/EDT estimated from chamber RH

// ── RH fallback status (EspNowStatusPacket.rhStatus) ─────────────────────────
#define RH_STATUS_UNKNOWN  0        // no usable RH trend yet
#define RH_STATUS_HEATING  1        // estimator warming up / moisture release rising
#define RH_STATUS_DRYING   2        // moisture release high, drying in progress
#define RH_STATUS_PLATEAU  3        // moisture release falling (late stage)
#define RH_STATUS_DRY      4        // moisture release has flattened out

// ────────────────────────────────────────────────────────────────────
// EspNowStatusPacket — Controller → HMI  (46 bytes)
// ────────────────────────────────────────────────────────────────────
#pragma pack(push, 1)
typedef struct {
    uint8_t  packetType;      // ESPNOW_PKT_STATUS (0x01)
    uint8_t  state;           // DSTATE_*
    uint8_t  flags;           // FLAG_* bitmask
    float    temperature;     // °C
    float    humidity;        // %
    float    weight;          // kg
    float    waterLoss;       // % water lost so far (ACTUAL load-cell value, held at last good sample in fallback)
    float    setpoint;        // target temperature °C
    float    waterLossTarget; // target water loss %
    float    pidOutput;       // PID output
    uint16_t runtimeSeconds;  // seconds since drying started (0 if not drying)
    uint32_t estimatedEDT;    // Estimated time to completion in seconds
    uint8_t  calcMode;        // CALC_MODE_LOADCELL / CALC_MODE_RH_FALLBACK
    uint8_t  rhStatus;        // RH_STATUS_* (only meaningful in RH fallback)
    uint8_t  loadCellZeroStreak; // consecutive 0.00 kg readings (0..255)
    float    rhWaterLoss;     // RH-ESTIMATED water loss %, never an actual measurement
    uint8_t  rhProgress;      // RH-ESTIMATED drying progress, 0..100 %
    uint8_t  checksum;        // XOR of bytes [0 .. sizeof-2]
} EspNowStatusPacket;         // 1+1+1+4+4+4+4+4+4+4+2+4+1+1+1+4+1+1 = 46 bytes
#pragma pack(pop)

// ────────────────────────────────────────────────────────────────────
// EspNowCmdPacket — HMI → Controller  (7 bytes)
// ────────────────────────────────────────────────────────────────────
#pragma pack(push, 1)
typedef struct {
    uint8_t  packetType;   // ESPNOW_PKT_CMD (0x02)
    uint8_t  cmdType;      // CMD_*
    float    value;        // optional float value (0.0 if unused)
    uint8_t  checksum;     // XOR of bytes [0 .. sizeof-2]
} EspNowCmdPacket;         // 1+1+4+1 = 7 bytes
#pragma pack(pop)

// ── Checksum helpers (inline — available on both platforms) ───────────────────
static inline uint8_t espnowCalcChecksum(const uint8_t* data, uint8_t len) {
    uint8_t cs = 0;
    for (uint8_t i = 0; i < len; i++) cs ^= data[i];
    return cs;
}

static inline uint8_t espnowStatusChecksum(const EspNowStatusPacket* p) {
    return espnowCalcChecksum((const uint8_t*)p, sizeof(EspNowStatusPacket) - 1);
}

static inline uint8_t espnowCmdChecksum(const EspNowCmdPacket* p) {
    return espnowCalcChecksum((const uint8_t*)p, sizeof(EspNowCmdPacket) - 1);
}

static inline bool espnowStatusValid(const EspNowStatusPacket* p) {
    return p->packetType == ESPNOW_PKT_STATUS &&
           p->checksum   == espnowStatusChecksum(p);
}

static inline bool espnowCmdValid(const EspNowCmdPacket* p) {
    return p->packetType == ESPNOW_PKT_CMD &&
           p->checksum   == espnowCmdChecksum(p);
}

#endif // ESPNOW_PROTOCOL_H
