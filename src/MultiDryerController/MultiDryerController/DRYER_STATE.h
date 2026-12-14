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
#include "RH_ESTIMATOR.h"   // RH-based fallback estimate (used when the scale dies)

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
#define DRYER_ZERO_STREAK_TICKS         5     // 5 consecutive 0.00 kg -> RH fallback
#define DRYER_ZERO_EPS_KG            0.01f    // <= this counts as a "0.00 kg" reading
#define DRYER_RECOVER_TICKS            10     // consecutive valid non-zero samples -> recover
#define DRYER_MIN_RUNTIME_S           300     // never auto-complete before 5 min
#define DRYER_COMPLETE_CONFIRM_S       10     // target must hold for 10 s
#define DRYER_START_BLOCKED_MS        10000   // HMI alert auto-clear time

// ── Session persistence (NVS) ────────────────────────────────────────────────
// Lets a drying session survive a controller reboot / watchdog reset:
//   - initial weight AND the load-cell zero reference (the HX711 tare offset
//     reported by the Arduino Uno) are saved, so weight/water-loss keep meaning
//     even after a full power cycle, where the offset can drift. On restore the
//     offset is pushed back to the Uno (no re-tare).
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
// Bumped 0xD3 → 0xD4 when RH-fallback mode / progress / estimated water loss
// became part of the saved session.
#define DRYER_PREFS_MAGIC       0xD4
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
static uint8_t       _zeroStreak      = 0;      // consecutive 0.00 kg readings
static uint8_t       _recoverTicks    = 0;      // consecutive valid non-zero samples in fallback
static uint8_t       _targetTicks     = 0;      // consecutive ticks at/above target
static bool          _loadCellFault   = false;  // true = scale unhealthy; no auto-complete
static bool          _rhFallback      = false;  // true = RH-based estimates are the active source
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

// RH fallback status exposed to the HMI. In LOADCELL mode the RH values are
// either 0 (fresh session) or the shadow estimate and must be ignored by the UI.
bool     getRhFallback()         { return _rhFallback; }
uint8_t  getCalcMode()           { return _rhFallback ? CALC_MODE_RH_FALLBACK : CALC_MODE_LOADCELL; }
uint8_t  getLoadCellZeroStreak() { return _zeroStreak; }
float    getRhWaterLoss()        { return rhGetWaterLoss(); }
uint8_t  getRhProgress() {
    float p = rhGetProgress();
    if (!isfinite(p) || p < 0.0f) p = 0.0f;
    if (p > 100.0f) p = 100.0f;
    return (uint8_t)(p + 0.5f);
}
uint8_t  getRhStatus()           { return rhGetStatus(); }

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
    _untrustedTicks = 0; _zeroStreak = 0; _recoverTicks = 0; _targetTicks = 0;
    _loadCellFault = false; _rhFallback = false; _startBlocked = false;
    _lastTickMs = millis();
    _lastSaveMs = millis();
    rhSessionStart(0.0f);     // prime the shadow estimator (no session yet)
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
    float         sum        = 0.0f;
    float         minW       =  1e9f;
    float         maxW       = -1e9f;
    uint8_t       samples    = 0;
    uint8_t       zeroSamples = 0;
    unsigned long started    = millis();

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
                if (w <= DRYER_ZERO_EPS_KG) zeroSamples++;
            }
        }
        delay(1);
    }

    // The HX711 produced no samples at all, or every sample was 0.00 kg. That
    // is exactly the failure this firmware handles: start the session anyway
    // but use the RH fallback estimate instead of inventing a weight reference.
    if (zeroSamples == samples) {
        Serial.println(F("[DRYER] no usable weight at START — starting in RH FALLBACK"));
        _initialWeightKg = 0.0f;                 // no pre-fault weight reference
        _weightKg        = 0.0f;
        _runMs = 0; _runtimeSeconds = 0; _estimatedEDT = 0; _waterLossPct = 0.0f;
        _untrustedTicks = 0; _zeroStreak = 0; _recoverTicks = 0; _targetTicks = 0;
        _loadCellFault  = true;
        _rhFallback     = true;
        _startBlocked   = false;
        _lastTickMs     = millis();
        _lastSaveMs     = millis();
        _state          = DSTATE_DRYING;
        rhSessionStart(0.0f);
        rhFallbackStart(0.0f, _waterLossTarget);
        if (TEMPERATURE_SETPOINT <= 0.0) {
            Serial.println(F("[DRYER] WARNING: no setpoint set — send SET_TEMPERATURE"));
        }
        startPID();
        saveDryingSession(DSTATE_DRYING);
        Serial.println(F("[DRYER] started in RH FALLBACK (estimated values, auto-complete disabled)"));
        return true;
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
    _untrustedTicks = 0; _zeroStreak = 0; _recoverTicks = 0; _targetTicks = 0;
    _loadCellFault = false;
    _rhFallback = false;
    _startBlocked = false;
    _lastTickMs = millis();
    _lastSaveMs = millis();
    _state = DSTATE_DRYING;
    rhSessionStart(0.0f);     // run the RH estimator in shadow mode from the start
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
    _untrustedTicks = 0; _zeroStreak = 0; _recoverTicks = 0; _targetTicks = 0;
    _loadCellFault = false; _rhFallback = false; _startBlocked = false;
    rhFallbackStop();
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

// ── RH fallback entry / recovery ─────────────────────────────────────────────
// Called from updateDrying() when the scale has failed (5 consecutive zero
// readings, 5 missing samples, or an implausible jump). The estimator is
// seeded with the last trustworthy load-cell progress so the displayed
// percentage does not restart from zero mid-session.
static void enterRhFallback() {
    if (_rhFallback) return;

    _rhFallback   = true;
    _loadCellFault = true;      // sensor really is unhealthy; HMI shows both flags
    _targetTicks  = 0;
    _recoverTicks = 0;

    // Seed progress on the same 0..100 scale the estimator uses.
    float seed;
    if (_waterLossTarget > 0.0f) {
        seed = (_waterLossPct / _waterLossTarget) * 100.0f;
    } else {
        seed = _waterLossPct;   // already a 0..100 nominal-scale percentage
    }
    seed = constrain(seed, 0.0f, 99.0f);

    rhFallbackStart(seed, _waterLossTarget);
    Serial.printf("[DRYER] RH FALLBACK engaged — load cell failed "
                  "(%u zero readings, %u bad ticks). Estimated progress seed %.1f %%. "
                  "Monitoring only; auto-complete disabled.\n",
                  (unsigned)_zeroStreak, (unsigned)_untrustedTicks, seed);
    saveDryingSession(DSTATE_DRYING);
}

// 10 consecutive valid non-zero samples re-enable the load cell. If a
// pre-fault initial weight exists, the water loss is re-anchored to the
// recovered reading without the normal per-tick jump guard; otherwise the
// current weight becomes the new reference and water loss restarts at 0 %.
static void recoverFromRhFallback(float w) {
    _rhFallback     = false;
    _loadCellFault  = false;
    _untrustedTicks = 0;
    _zeroStreak     = 0;
    _recoverTicks   = 0;
    _targetTicks    = 0;
    rhFallbackStop();

    if (_initialWeightKg >= DRYER_MIN_INITIAL_KG) {
        float loss = (_initialWeightKg - w) / _initialWeightKg * 100.0f;
        loss = constrain(loss, 0.0f, 100.0f);
        _waterLossPct = loss;         // re-anchor: skip the jump guard once
        Serial.printf("[DRYER] RH fallback recovered — load cell valid again "
                      "(%.3f kg, water loss %.1f %%). Load-cell calculations resumed.\n",
                      w, loss);
    } else {
        _initialWeightKg = w;         // no pre-fault reference: use current weight
        _weightKg        = w;
        _waterLossPct    = 0.0f;
        Serial.printf("[DRYER] RH fallback recovered — re-anchored at %.3f kg; "
                      "water loss reset to 0 %%.\n", w);
    }

    _lastSaveMs = millis();
    saveDryingSession(DSTATE_DRYING);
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

    // Count consecutive genuine 0.00 kg readings separately from missing
    // samples: the user requirement is specifically "5 zero readings".
    bool zeroReading = haveSample && (w <= DRYER_ZERO_EPS_KG);

    if (!trusted) {
        if (_untrustedTicks < 255) _untrustedTicks++;
        if (_untrustedTicks >= DRYER_SENSOR_FAULT_TICKS && !_loadCellFault) {
            _loadCellFault = true;
            Serial.printf("[DRYER] LOAD CELL FAULT — %u s without a usable weight; "
                          "auto-complete blocked\n", (unsigned)_untrustedTicks);
        }
    }

    if (_state != DSTATE_DRYING) {
        _zeroStreak = 0;   // zero weight is normal while idle/paused
        if (trusted && !_rhFallback) {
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

    // The RH estimator runs every active tick in shadow mode, so a fallback
    // switch is immediate and the baseline/peak are already learned.
    rhUpdate((float)CURRENT_TEMPERATURE, CURRENT_HUMIDITY, sht31OK);

    if (zeroReading) {
        if (_zeroStreak < 255) _zeroStreak++;
    } else if (haveSample) {
        _zeroStreak = 0;
    }

    // Enter RH fallback on the 5th consecutive zero reading (or any load-cell
    // fault such as no conversions at all).
    if (!_rhFallback &&
        (_zeroStreak >= DRYER_ZERO_STREAK_TICKS || _loadCellFault)) {
        enterRhFallback();
    }

    if (_rhFallback) {
        // Recovery needs 10 consecutive valid, plausible non-zero samples.
        if (haveSample && w > DRYER_ZERO_EPS_KG && w <= DRYER_MAX_INITIAL_KG) {
            if (_recoverTicks < 255) _recoverTicks++;
        } else {
            _recoverTicks = 0;
        }

        if (_recoverTicks >= DRYER_RECOVER_TICKS) {
            recoverFromRhFallback(w);
            return;
        }

        // The displayed EDT changes only when rhUpdate() does its 10-minute
        // refresh; between refreshes the previous value is held. The last
        // load-cell EDT is preserved until the first RH value exists.
        if (rhGetProgress() >= 99.5f) {
            _estimatedEDT = 0;
        } else {
            uint32_t rhEdt = rhGetEdt();
            if (rhEdt > 0) _estimatedEDT = rhEdt;
        }

        // Estimated values must never auto-complete a session.
        _targetTicks = 0;

        if (now - _lastSaveMs >= DRYER_SAVE_INTERVAL_MS) {
            _lastSaveMs = now;
            saveDryingSession(DSTATE_DRYING);
        }
        return;
    }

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
    if (loadCellOffsetKnown()) {
        prefs.putLong("hxoff", (int64_t)loadCellGetOffset());   // zero reference
    }
    // RH fallback state — kept so a reboot mid-fallback keeps the estimate and
    // the HMI mode instead of silently reverting to a stale load-cell value.
    prefs.putBool("rhFb", _rhFallback);
    prefs.putFloat("rhProg", rhGetProgress());
    prefs.putFloat("rhWl", rhGetWaterLoss());
    prefs.putULong("edt", _estimatedEDT);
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
    bool     savedRhFb   = prefs.getBool("rhFb", false);
    float    savedRhProg = prefs.getFloat("rhProg", 0.0f);
    float    savedRhWl   = prefs.getFloat("rhWl", 0.0f);
    uint32_t savedEdt    = prefs.getULong("edt", 0);
    // The zero reference lives on the Uno now, but mirror it in the session so
    // a restore still works if the Uno was re-flashed / replaced. Only apply a
    // value that was actually saved: a missing key would otherwise zero the
    // offset and destroy the stored calibration reference.
    bool     haveOffset  = prefs.isKey("hxoff");
    long     savedOffset = (long)prefs.getLong("hxoff", 0);
    prefs.end();

    if (haveOffset) {
        loadCellSetOffset(savedOffset);   // re-apply zero reference
    }

    // A saved reference that is too small cannot produce a meaningful loss %.
    // Discard it — unless the session was explicitly in RH fallback, where no
    // load-cell reference is expected (initW is legitimately 0).
    if (_initialWeightKg < DRYER_MIN_INITIAL_KG && !savedRhFb) {
        Serial.printf("[DRYER] saved session discarded — initW %.3f kg below minimum\n",
                      _initialWeightKg);
        _state = DSTATE_IDLE;
        _initialWeightKg = 0.0f;
        _waterLossPct = 0.0f;
        _runMs = 0; _runtimeSeconds = 0;
        _rhFallback = false;
        rhSessionStart(0.0f);
        clearDryingSession();
        return;
    }

    _state = (savedState == DSTATE_PAUSED) ? DSTATE_PAUSED : DSTATE_DRYING;
    _lastTickMs = millis();
    _lastSaveMs = millis();
    _untrustedTicks = 0;
    _zeroStreak = 0;
    _recoverTicks = 0;
    _targetTicks = 0;
    _startBlocked = false;
    _rhFallback = savedRhFb;
    _loadCellFault = savedRhFb;
    _estimatedEDT = savedEdt;

    rhSessionStart(savedRhProg);
    if (savedRhFb) {
        rhFallbackStart(savedRhProg, _waterLossTarget);
        rhSetWaterLoss(savedRhWl);
    }

    // A fresh read with the restored offset. If the HX711 is not ready yet,
    // leave the cached weight at zero and let the fault/health logic hold off
    // completion until real samples arrive.
    float w;
    _weightKg = readValidWeight(w) ? w : 0.0f;

    Serial.printf("[DRYER] RESUMED session (%s%s) — initW %.3f kg, elapsed %lus, "
                  "setpoint %.1f C, wlTgt %.1f %%%s\n",
                  _state == DSTATE_PAUSED ? "PAUSED" : "DRYING",
                  _rhFallback ? ", RH FALLBACK" : "",
                  _initialWeightKg, (unsigned long)_runtimeSeconds,
                  TEMPERATURE_SETPOINT, _waterLossTarget,
                  _rhFallback ? ", estimated values active" : "");

    if (_state == DSTATE_DRYING) {
        startPID();   // continue heating — SHT31 vent-guard protects if sensor is lost
    }
}

#endif // DRYER_STATE_H
