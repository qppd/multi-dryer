// DRYER_STATE.h
// Multi Dryer Controller — drying state machine + water-loss tracking.
//
// States (DSTATE_* from espnow_protocol.h — shared with the HMI):
//       IDLE ──START──► DRYING ──auto (target reached)──► COMPLETE
//        ▲              │  ▲
//        │ STOP         ▼  │ RESUME
//        │            PAUSED
//
// Water loss % = (initialWeight − currentWeight) / initialWeight × 100.
// When waterLossTarget > 0 and waterLoss reaches it SUSTAINED for a few
// seconds, the cycle auto-completes (heater/fans off). Target 0.0 disables
// auto-complete (STOP_DRYING ends it).
//
// All weight reads flow through this module (1 Hz cache) so the ESP-NOW status
// packet and the water-loss math always use the same value.
//
// SAFETY RULES (added after premature "100 % / COMPLETE" reports):
//   1. A missing HX711 sample is NEVER treated as 0 kg. Last good weight is
//      held; a sustained loss of valid samples raises a load-cell fault and
//      disables auto-complete.
//   2. A water-loss jump larger than DRYER_MAX_LOSS_STEP_PCT in one 1 Hz tick
//      is rejected (no physical drying step can be that fast).
//   3. Completion requires the target to be met for DRYER_COMPLETE_CONFIRM_S
//      consecutive ticks AND at least DRYER_MIN_RUNTIME_S of runtime.
//   4. The recorded initial weight must be stable and above a minimum, so a
//      boot-time TARE with product already on the scale cannot create a tiny
//      denominator that saturates at 100 %.

#ifndef DRYER_STATE_H
#define DRYER_STATE_H

#include <Preferences.h>
#include "espnow_protocol.h"
#include "LOADCELL_CONFIG.h"
#include "PID_CONFIG.h"

#define DRYER_TICK_MS  1000

// ── Auto-complete / plausibility guards ──────────────────────────────────────
#define DRYER_MIN_INITIAL_KG          0.50f  // reject START below this reference
#define DRYER_MAX_INITIAL_KG        250.00f  // sanity limit (200 kg machine)
#define DRYER_START_SAMPLES             5     // readings averaged for initW
#define DRYER_START_TIMEOUT_MS        2000    // max time spent sampling at START
#define DRYER_START_STABLE_SPAN_KG     0.10f  // max-min over the start samples
#define DRYER_MIN_WEIGHT_FRACTION      0.02f  // weight below 2 % of initW = suspect
#define DRYER_MAX_LOSS_STEP_PCT        5.0f   // max trusted change per 1 s tick
#define DRYER_SENSOR_FAULT_TICKS        5     // 5 s of bad samples -> fault
#define DRYER_MIN_RUNTIME_S           300     // never auto-complete before 5 min
#define DRYER_COMPLETE_CONFIRM_S       10     // target must hold for 10 s
#define DRYER_START_BLOCKED_MS        10000   // HMI alert auto-clear time

// ── Session persistence (NVS) ────────────────────────────────────────────────
// Lets a drying session survive a controller reboot / watchdog reset:
//   - initial weight AND the HX711 raw offset (the zero reference) are saved,
//     so weight/water-loss keep meaning even after a full power cycle, where
//     the HX711 offset drifts. On restore the offset is re-applied (no re-tare).
//   - elapsed runtime, water-loss target and temperature setpoint are restored.
//   - An active session (DRYING/PAUSED) resumes automatically on boot;
//     DRYING re-enables the PID. TARE/CALIBRATE are blocked while a session is
//     active (see espnow_link.h) so a stray TARE cannot destroy the restored
//     zero reference.
#define DRYER_PREFS_NS          "drying"
// Bumped 0xD1 → 0xD2 with the HX711_ADC driver swap: the old library stored
// the tare offset as a signed raw value, HX711_ADC stores offset-binary raw
// data. A session saved by the previous firmware would restore a wrong zero
// point, so old sessions are deliberately discarded once after the update.
// Bumped 0xD2 → 0xD3 when the current water-loss % became part of the saved
// session (needed to validate the first post-restore weight sample).
#define DRYER_PREFS_MAGIC       0xD3
#define DRYER_SAVE_INTERVAL_MS  30000   // periodic save cadence while drying

// ── Tracking state (single writer: updateDrying(), loop context) ─────────────
static uint8_t       _state           = DSTATE_IDLE;
static float         _waterLossPct    = 0.0f;
static float         _waterLossTarget = 0.0f;   // 0 = auto-complete disabled
static float         _weightKg        = 0.0f;   // cached, refreshed at 1 Hz
static float         _initialWeightKg = 0.0f;
static unsigned long _runMs           = 0;      // drying time, pauses excluded
static unsigned long _lastTickMs      = 0;
static unsigned long _lastSaveMs      = 0;      // periodic session-save throttle
static uint32_t      _runtimeSeconds  = 0;
static uint32_t      _estimatedEDT    = 0;      // seconds; 0 = unknown

// ── Weight health / completion guards ────────────────────────────────────────
static uint8_t       _untrustedTicks  = 0;      // consecutive bad/implausible samples
static uint8_t       _targetTicks     = 0;      // consecutive ticks at/above target
static bool          _loadCellFault   = false;  // true = scale unhealthy; no auto-complete
static bool          _startBlocked    = false;  // last START was rejected
static unsigned long _startBlockedMs  = 0;

// ── Getters (used by the ESP-NOW status packet) ──────────────────────────────
uint8_t  getDryerState()      { return _state; }
float    getWaterLoss()       { return _waterLossPct; }
float    getWaterLossTarget() { return _waterLossTarget; }
float    getWeightKg()        { return _weightKg; }
uint32_t getRuntimeSeconds()  { return _runtimeSeconds; }
uint32_t getEstimatedEDT()    { return _estimatedEDT; }
bool     getLoadCellFault()   { return _loadCellFault; }
bool     getStartBlocked()    { return _startBlocked; }

// Forward declarations — persistence functions are defined at the bottom
static void saveDryingSession(uint8_t state);
static void clearDryingSession();
static void persistDryerConfig();
static void restoreDryingSession();

// A sample is usable only when the HX711 produced a fresh, finite conversion.
// Never substitute 0 kg for a missing sample (a missing sample returns false).
static bool readValidWeight(float& kg) {
    return readLoadCellChecked(kg);
}

static void rejectStart(const char* reason) {
    _startBlocked      = true;
    _startBlockedMs    = millis();
    Serial.printf("[DRYER] START rejected — %s\n", reason);
}

// ── Control ───────────────────────────────────────────────────────────────────
void setWaterLossTarget(float pct) {
    _waterLossTarget = constrain(pct, 0.0f, 100.0f);
    Serial.printf("[DRYER] water-loss target %.1f %%\n", _waterLossTarget);
}

void initDrying() {
    _state = DSTATE_IDLE;
    _waterLossPct = 0.0f; _waterLossTarget = 0.0f;
    _weightKg = 0.0f; _initialWeightKg = 0.0f;
    _runMs = 0; _runtimeSeconds = 0; _estimatedEDT = 0;
    _untrustedTicks = 0; _targetTicks = 0;
    _loadCellFault = false; _startBlocked = false;
    _lastTickMs = millis();
    _lastSaveMs = millis();
    restoreDryingSession();   // auto-resume an interrupted session, if any
}

// Fresh session: sample + validate initial weight, start PID, begin tracking.
// Returns false (and sets the start-blocked flag) when the scale is not usable.
bool startDrying() {
    if (_state == DSTATE_DRYING) {
        Serial.println(F("[DRYER] already drying"));
        return false;
    }

    // Average several readings so a single noise spike cannot become the
    // water-loss denominator. Requires the HX711 to actually be producing
    // fresh samples, and the reading to be reasonably stable.
    float         sum      = 0.0f;
    float         minW     =  1e9f;
    float         maxW     = -1e9f;
    uint8_t       samples  = 0;
    unsigned long started  = millis();

    while (samples < DRYER_START_SAMPLES &&
           (millis() - started) < DRYER_START_TIMEOUT_MS) {
        // Only count a fresh conversion, so 5 samples really means 5 samples.
        if (updateLoadCell()) {
            float w;
            if (readValidWeight(w)) {
                sum += w;
                if (w < minW) minW = w;
                if (w > maxW) maxW = w;
                samples++;
            }
        }
        delay(1);
    }

    if (samples < DRYER_START_SAMPLES) {
        rejectStart("load cell not producing samples");
        return false;
    }

    float initial = sum / (float)samples;
    if (initial < DRYER_MIN_INITIAL_KG) {
        rejectStart("initial weight too low (empty scale or product was tared out)");
        return false;
    }
    if (initial > DRYER_MAX_INITIAL_KG) {
        rejectStart("initial weight above machine limit");
        return false;
    }
    if ((maxW - minW) > DRYER_START_STABLE_SPAN_KG) {
        rejectStart("weight is still settling");
        return false;
    }

    if (_state != DSTATE_IDLE) {
        Serial.println(F("[DRYER] starting fresh session (restart)"));
    }

    _initialWeightKg = initial;
    _weightKg        = initial;
    _runMs = 0; _runtimeSeconds = 0; _estimatedEDT = 0; _waterLossPct = 0;
    _untrustedTicks = 0; _targetTicks = 0;
    _loadCellFault = false;
    _startBlocked = false;
    _lastTickMs = millis();
    _lastSaveMs = millis();
    _state = DSTATE_DRYING;
    if (TEMPERATURE_SETPOINT <= 0.0) {
        Serial.println(F("[DRYER] WARNING: no setpoint set — send SET_TEMPERATURE"));
    }
    startPID();
    saveDryingSession(DSTATE_DRYING);
    Serial.printf("[DRYER] started. Initial weight %.3f kg (%u samples, span %.3f kg)\n",
                  _initialWeightKg, (unsigned)samples, (maxW - minW));
    return true;
}

void stopDrying() {
    stopPID();   // all SSRs off
    _state = DSTATE_IDLE;
    _runMs = 0; _runtimeSeconds = 0; _estimatedEDT = 0;
    _waterLossPct = 0; _initialWeightKg = 0;
    _untrustedTicks = 0; _targetTicks = 0;
    _loadCellFault = false; _startBlocked = false;
    clearDryingSession();   // session over — nothing to resume later
    Serial.println(F("[DRYER] stopped"));
}

void pauseDrying() {
    if (_state != DSTATE_DRYING) return;
    stopPID();   // all SSRs off
    _state = DSTATE_PAUSED;
    _targetTicks = 0;
    saveDryingSession(DSTATE_PAUSED);
    Serial.println(F("[DRYER] paused (session saved)"));
}

void resumeDrying() {
    if (_state != DSTATE_PAUSED) return;
    _state = DSTATE_DRYING;
    _targetTicks = 0;
    startPID();
    saveDryingSession(DSTATE_DRYING);
    Serial.println(F("[DRYER] resumed (session saved)"));
}

// ── 1 Hz tick (call every loop(); throttled internally) ──────────────────────
void updateDrying() {
    unsigned long now = millis();
    if (now - _lastTickMs < DRYER_TICK_MS) return;
    unsigned long elapsed = now - _lastTickMs;
    _lastTickMs = now;

    // Auto-clear the transient START-blocked indication.
    if (_startBlocked && (now - _startBlockedMs) >= DRYER_START_BLOCKED_MS) {
        _startBlocked = false;
    }

    // Weight cache — refreshed at 1 Hz in every state so the HMI always sees
    // live weight. Missing/negative readings do NOT overwrite the last good
    // value used by the water-loss math.
    float w = 0.0f;
    bool  haveSample = readValidWeight(w);
    if (haveSample) _weightKg = w;

    // While drying, a sample below a small fraction of the initial weight is
    // treated as suspect (0 kg = "100 % loss" must never be trusted).
    bool trusted = haveSample;
    if (_state == DSTATE_DRYING && _initialWeightKg >= DRYER_MIN_INITIAL_KG) {
        trusted = haveSample && (w >= _initialWeightKg * DRYER_MIN_WEIGHT_FRACTION);
    }

    if (!trusted) {
        if (_untrustedTicks < 255) _untrustedTicks++;
        if (_untrustedTicks >= DRYER_SENSOR_FAULT_TICKS && !_loadCellFault) {
            _loadCellFault = true;
            Serial.printf("[DRYER] LOAD CELL FAULT — %u s without a usable weight; "
                          "auto-complete blocked\n", (unsigned)_untrustedTicks);
        }
    }

    if (_state != DSTATE_DRYING) {
        if (trusted) {
            _untrustedTicks = 0;
            if (_loadCellFault) {
                _loadCellFault = false;
                Serial.println(F("[DRYER] load cell recovered"));
            }
        }
        return;
    }

    _runMs += elapsed;
    _runtimeSeconds = _runMs / 1000UL;

    if (!trusted) {
        _targetTicks = 0;   // never complete on missing/suspect weight
        return;
    }

    // Water loss from the session's initial weight (validated at START).
    if (_initialWeightKg >= DRYER_MIN_INITIAL_KG) {
        float loss = (_initialWeightKg - w) / _initialWeightKg * 100.0f;
        if (loss < 0.0f) loss = 0.0f;
        if (loss > 100.0f) loss = 100.0f;

        if (fabsf(loss - _waterLossPct) > DRYER_MAX_LOSS_STEP_PCT) {
            // No physical drying step can move the loss this far in one second.
            if (_untrustedTicks < 255) _untrustedTicks++;
            if (_untrustedTicks >= DRYER_SENSOR_FAULT_TICKS && !_loadCellFault) {
                _loadCellFault = true;
                Serial.printf("[DRYER] LOAD CELL FAULT — implausible water-loss jump "
                              "%.1f -> %.1f %% in one tick; auto-complete blocked\n",
                              _waterLossPct, loss);
            }
            _targetTicks = 0;
            return;
        }

        _waterLossPct = loss;
        _untrustedTicks = 0;
        if (_loadCellFault) {
            _loadCellFault = false;
            Serial.println(F("[DRYER] load cell recovered"));
        }
    } else {
        _waterLossPct = 0.0f;
    }

    // Rate-based estimate: remaining % ÷ %/s
    if (_waterLossTarget > 0.0f && _waterLossPct < _waterLossTarget && _runtimeSeconds > 0) {
        float ratePctPerSec = _waterLossPct / (float)_runtimeSeconds;
        if (ratePctPerSec > 0.0001f) {
            _estimatedEDT = (uint32_t)((_waterLossTarget - _waterLossPct) / ratePctPerSec);
        } else {
            _estimatedEDT = 0;
        }
    }

    // Auto-complete only after the target holds for several consecutive ticks
    // and the cycle has run long enough to be a real drying session.
    if (_waterLossTarget > 0.0f && _waterLossPct >= _waterLossTarget &&
        _runtimeSeconds >= DRYER_MIN_RUNTIME_S) {
        if (_targetTicks < 255) _targetTicks++;
    } else {
        _targetTicks = 0;
    }

    if (_targetTicks >= DRYER_COMPLETE_CONFIRM_S) {
        Serial.printf("[DRYER] COMPLETE — water loss %.1f %% held at target %.1f %% "
                      "for %u s (runtime %lus)\n",
                      _waterLossPct, _waterLossTarget,
                      (unsigned)_targetTicks, (unsigned long)_runtimeSeconds);
        _estimatedEDT = 0;   // no longer meaningful once complete
        stopPID();
        _state = DSTATE_COMPLETE;
        _targetTicks = 0;
        clearDryingSession();   // finished — nothing to resume later
    }

    // Periodic save while drying, so a mid-session reboot loses at most
    // DRYER_SAVE_INTERVAL_MS of elapsed runtime. Guarded on DRYING so the
    // auto-complete tick can never re-save a finished session as active.
    if (_state == DSTATE_DRYING && now - _lastSaveMs >= DRYER_SAVE_INTERVAL_MS) {
        _lastSaveMs = now;
        saveDryingSession(DSTATE_DRYING);
    }
}

// ── NVS session persistence ──────────────────────────────────────────────────
static void saveDryingSession(uint8_t state) {
    Preferences prefs;
    prefs.begin(DRYER_PREFS_NS, false);
    prefs.putUChar("magic", DRYER_PREFS_MAGIC);
    prefs.putUChar("state", state);
    prefs.putFloat("initW", _initialWeightKg);
    prefs.putFloat("wlPct", _waterLossPct);   // baseline for the post-restore sample
    prefs.putULong("runMs", _runMs);
    prefs.putFloat("wlTgt", _waterLossTarget);
    prefs.putFloat("setpt", (float)TEMPERATURE_SETPOINT);
    prefs.putLong("hxoff", (int64_t)loadCellGetOffset());   // zero reference
    prefs.end();
}

static void clearDryingSession() {
    Preferences prefs;
    prefs.begin(DRYER_PREFS_NS, false);
    prefs.putUChar("state", DSTATE_IDLE);   // IDLE = no active session
    prefs.end();
}

// Persist the configured setpoint + water-loss target so a reboot keeps the
// HMI's values even when no session is active. Called from the ESP-NOW
// command handler whenever the HMI changes a parameter. Doesn't touch the
// session keys (initW/wlPct/runMs/hxoff/state) — those are owned by
// saveDryingSession()/clearDryingSession(), which write the marker on every
// transition. Writing 'state' here could resurrect a completed session: the
// marker is IDLE after auto-complete, but COMPLETE written here would restore
// as DRYING with stale weight data.
static void persistDryerConfig() {
    Preferences prefs;
    prefs.begin(DRYER_PREFS_NS, false);
    prefs.putUChar("magic", DRYER_PREFS_MAGIC);
    prefs.putFloat("wlTgt", _waterLossTarget);
    prefs.putFloat("setpt", (float)TEMPERATURE_SETPOINT);
    prefs.end();
}

// Called from initDrying() — restores the last configured values and, if one
// was active, resumes the interrupted session.
static void restoreDryingSession() {
    Preferences prefs;
    prefs.begin(DRYER_PREFS_NS, true);
    if (prefs.getUChar("magic", 0) != DRYER_PREFS_MAGIC) { prefs.end(); return; }
    uint8_t savedState = prefs.getUChar("state", DSTATE_IDLE);

    // Config (setpoint + water-loss target) survives even when no session is
    // active, so a reboot keeps the HMI's configured values.
    TEMPERATURE_SETPOINT = (double)prefs.getFloat("setpt", (float)TEMPERATURE_SETPOINT);
    _waterLossTarget     = prefs.getFloat("wlTgt", _waterLossTarget);
    Serial.printf("[DRYER] config restored — setpoint %.1f C, wlTgt %.1f %%\n",
                  TEMPERATURE_SETPOINT, _waterLossTarget);

    if (savedState == DSTATE_IDLE) { prefs.end(); return; }

    _initialWeightKg     = prefs.getFloat("initW", 0.0f);
    _waterLossPct        = prefs.getFloat("wlPct", 0.0f);
    _runMs               = prefs.getULong("runMs", 0);
    _runtimeSeconds      = _runMs / 1000UL;
    loadCellSetOffset((long)prefs.getLong("hxoff", 0));   // re-apply zero reference
    prefs.end();

    // A saved reference that is too small cannot produce a meaningful loss %.
    // Discard it instead of resuming a session that would complete instantly.
    if (_initialWeightKg < DRYER_MIN_INITIAL_KG) {
        Serial.printf("[DRYER] saved session discarded — initW %.3f kg below minimum\n",
                      _initialWeightKg);
        _state = DSTATE_IDLE;
        _initialWeightKg = 0.0f;
        _waterLossPct = 0.0f;
        _runMs = 0; _runtimeSeconds = 0;
        clearDryingSession();
        return;
    }

    _state = (savedState == DSTATE_PAUSED) ? DSTATE_PAUSED : DSTATE_DRYING;
    _lastTickMs = millis();
    _lastSaveMs = millis();
    _untrustedTicks = 0;
    _targetTicks = 0;
    _loadCellFault = false;
    _startBlocked = false;

    // A fresh read with the restored offset. If the HX711 is not ready yet,
    // leave the cached weight at zero and let the fault/health logic hold off
    // completion until real samples arrive.
    float w;
    _weightKg = readValidWeight(w) ? w : 0.0f;

    Serial.printf("[DRYER] RESUMED session (%s) — initW %.3f kg, elapsed %lus, "
                  "setpoint %.1f C, wlTgt %.1f %%\n",
                  _state == DSTATE_PAUSED ? "PAUSED" : "DRYING",
                  _initialWeightKg, (unsigned long)_runtimeSeconds,
                  TEMPERATURE_SETPOINT, _waterLossTarget);

    if (_state == DSTATE_DRYING) {
        startPID();   // continue heating — SHT31 vent-guard protects if sensor is lost
    }
}

#endif // DRYER_STATE_H
