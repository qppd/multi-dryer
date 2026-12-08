// RH_ESTIMATOR.h
// Multi Dryer Controller — Relative-Humidity based drying estimate.
//
// This module is the *fallback* estimator used when the HX711 load cell is
// disconnected, unresponsive, or stuck at 0.00 kg. It never replaces a real
// weight measurement: it only derives a drying-progress trend from the SHT31
// chamber temperature/humidity and reports it clearly as an ESTIMATE.
//
// ── Method ───────────────────────────────────────────────────────────────────
// 1. Convert every valid SHT31 sample to absolute humidity (g/m³) with the
//    Magnus formula. Working in g/m³ instead of %RH removes the strong
//    temperature dependence of relative humidity (the chamber heats up during
//    the cycle).
//
//        es = 6.112 * exp(17.62*T / (243.12+T))      [hPa]
//        e  = RH/100 * es
//        AH = 216.7 * e / (273.15+T)                 [g/m³]
//
// 2. During the first RH_EST_WARMUP_S seconds of a session, learn the ambient
//    absolute-humidity baseline. Afterwards the baseline is frozen for the
//    session.
//
// 3. Moisture release proxy:  excess = max(0, AH - baseline).
//    This rises while the product releases water and falls again as the
//    product approaches dryness. It is smoothed with a 60 s EWMA.
//
// 4. Track the peak smoothed excess. Assuming a falling-rate drying curve,
//    the remaining moisture is proportional to excess/peak, so
//
//        raw progress % = 100 * (1 - excess / peak)
//
//    The estimate is 0 while moisture release is still rising, then grows
//    monotonically as it decays. A seed percentage (the last trustworthy
//    load-cell water-loss progress at the moment of the fault) is applied so
//    fallback does not restart from zero mid-session.
//
// 5. RH-based EDT is the projection of that progress rate:
//
//        EDT = (100 - progress) / (Δprogress / Δt)
//
//    It is recalculated ONLY every RH_EST_EDT_UPDATE_MS (10 minutes) and the
//    last valid value is held in between, exactly as required by the UI spec.
//
// 6. RH-based water loss is reported on the same 0..100 % scale as the
//    load-cell value but must never be confused with a measurement:
//
//        estimated water loss % = progress/100 * scale
//
//    scale = configured water-loss target (if > 0), else 100 % (full-dry
//    nominal scale). The HMI marks this value with a leading '~' and the
//    calculation mode "RH FALLBACK".
//
// The estimator never fabricates a temperature/humidity reading: when the
// SHT31 is invalid the status becomes RH_STATUS_UNKNOWN and the last estimated
// values are simply held (no new data is invented).
//
// Safety: RH fallback is monitoring only. It does NOT auto-complete a drying
// session, because an RH estimate is not a weight measurement. The heater,
// fans and all existing safety controls (SHT31 vent guard, fail-safe SSRs,
// pause/stop) continue to operate unchanged.

#ifndef RH_ESTIMATOR_H
#define RH_ESTIMATOR_H

#include <Arduino.h>
#include <math.h>
#include "espnow_protocol.h"

// ── Tuning / limits ──────────────────────────────────────────────────────────
#define RH_EST_WARMUP_S              120UL      // s of baseline learning
#define RH_EST_EDT_UPDATE_MS         600000UL   // 10 min EDT refresh (spec)
#define RH_EST_EDT_MAX_S             604800UL   // clamp: 7 days
#define RH_EST_MIN_PEAK_AH           0.05f      // g/m³ — below this there is no trend
#define RH_EST_SMOOTH_TAU_S          60.0f      // excess EWMA time constant
#define RH_EST_TREND_TAU_S           180.0f     // excess slope EWMA time constant
#define RH_EST_MIN_EDT_DELTA_PCT     0.20f      // progress must move this much
#define RH_EST_DRY_PROGRESS_PCT      92.0f      // "DRY" progress threshold
#define RH_EST_PLATEAU_PROGRESS_PCT  60.0f      // "PLATEAU" progress threshold
#define RH_EST_DRY_TREND_AH_PER_MIN  0.01f      // |d(excess)/dt| considered flat

// ── State (single writer: updateDrying(), loop context) ──────────────────────
static float          _rhAhBaseline      = NAN;
static float          _rhExcessSmooth    = 0.0f;
static float          _rhExcessTrend     = 0.0f;   // g/m³ per minute
static float          _rhExcessPeak      = 0.0f;
static float          _rhRawProgress     = 0.0f;   // 0..100
static float          _rhProgress        = 0.0f;   // 0..100 (seeded/adjusted)
static float          _rhOffsetProgress  = 0.0f;   // progress at fallback start
static float          _rhRefRaw          = 0.0f;   // raw progress at fallback start
static float          _rhWaterLossPct    = 0.0f;   // estimated water loss %
static float          _rhTargetWlPct     = 0.0f;
static float          _rhEdtPrevProgress = 0.0f;
static bool           _rhActive          = false;
static bool           _rhValid           = false;
static bool           _rhHaveSample      = false;
static uint8_t        _rhStatus          = RH_STATUS_UNKNOWN;
static uint32_t       _rhEdt             = 0;      // seconds, 0 = unknown
static unsigned long  _rhSessionStartMs  = 0;
static unsigned long  _rhLastMs          = 0;
static unsigned long  _rhLastEdtMs       = 0;
static unsigned long  _rhPrevEdtMs       = 0;

static inline float rhClampF(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

// Absolute humidity in g/m³ from temperature °C and relative humidity %.
static inline float rhAbsoluteHumidity(float tempC, float rhPct) {
    if (!isfinite(tempC) || !isfinite(rhPct)) return NAN;
    if (tempC < -40.0f || tempC > 125.0f) return NAN;
    rhPct = rhClampF(rhPct, 0.0f, 100.0f);
    float es = 6.112f * expf(17.62f * tempC / (243.12f + tempC));
    float e  = (rhPct / 100.0f) * es;
    float ah = 216.7f * e / (273.15f + tempC);
    return isfinite(ah) ? ah : NAN;
}

// Start a new drying session in shadow mode. seedProgressPct lets a restored
// session continue from its saved RH progress (0 for a fresh start).
static void rhSessionStart(float seedProgressPct) {
    _rhAhBaseline      = NAN;
    _rhExcessSmooth    = 0.0f;
    _rhExcessTrend     = 0.0f;
    _rhExcessPeak      = 0.0f;
    _rhRawProgress     = 0.0f;
    _rhOffsetProgress  = rhClampF(seedProgressPct, 0.0f, 100.0f);
    _rhProgress        = _rhOffsetProgress;
    _rhRefRaw          = 0.0f;
    _rhWaterLossPct    = 0.0f;
    _rhTargetWlPct     = 0.0f;
    _rhEdtPrevProgress = _rhProgress;
    _rhActive          = false;
    _rhValid           = false;
    _rhHaveSample      = false;
    _rhStatus          = RH_STATUS_UNKNOWN;
    _rhEdt             = 0;

    unsigned long now   = millis();
    _rhSessionStartMs   = now;
    _rhLastMs           = now;
    _rhLastEdtMs        = now;
    _rhPrevEdtMs        = now;
}

// Switch the estimator from shadow mode to the active fallback source.
// seedProgressPct should be the last trustworthy load-cell progress
// (waterLoss/target*100) or 0 when no trustworthy reference exists.
static void rhFallbackStart(float seedProgressPct, float targetWaterLossPct) {
    unsigned long now  = millis();
    _rhActive          = true;
    _rhOffsetProgress  = rhClampF(seedProgressPct, 0.0f, 99.0f);
    _rhProgress        = _rhOffsetProgress;
    _rhRefRaw          = rhClampF(_rhRawProgress, 0.0f, 99.5f);
    _rhTargetWlPct     = rhClampF(targetWaterLossPct, 0.0f, 100.0f);
    _rhWaterLossPct    = _rhProgress / 100.0f *
                         (_rhTargetWlPct > 0.0f ? _rhTargetWlPct : 100.0f);
    _rhEdtPrevProgress = _rhProgress;
    _rhEdt             = 0;          // keep the previous EDT until the first 10-min RH update
    _rhLastEdtMs       = now;        // first RH EDT refresh 10 minutes from now
    _rhPrevEdtMs       = now;
}

static void rhFallbackStop() {
    _rhActive = false;
    _rhStatus = RH_STATUS_UNKNOWN;
}

// 1 Hz update while a drying session is active. Call even when the load cell
// is healthy — the estimator runs in shadow mode so a seamless switch is
// available the moment the scale fails.
static void rhUpdate(float tempC, float rhPct, bool sensorOk) {
    unsigned long now = millis();
    float dt = (now - _rhLastMs) / 1000.0f;
    if (dt <= 0.0f) dt = 1.0f;
    if (dt > 10.0f) dt = 10.0f;
    _rhLastMs = now;

    _rhValid = sensorOk && isfinite(tempC) && isfinite(rhPct) &&
               tempC >= -40.0f && tempC <= 125.0f &&
               rhPct >= 0.0f && rhPct <= 100.0f;
    if (!_rhValid) {
        _rhStatus = RH_STATUS_UNKNOWN;   // hold last estimates, invent nothing
        return;
    }

    float ah = rhAbsoluteHumidity(tempC, rhPct);
    if (!isfinite(ah)) {
        _rhValid  = false;
        _rhStatus = RH_STATUS_UNKNOWN;
        return;
    }
    _rhHaveSample = true;

    unsigned long elapsedS = (now - _rhSessionStartMs) / 1000UL;

    // ── Baseline (ambient absolute humidity), learned once per session ──────
    if (!isfinite(_rhAhBaseline)) _rhAhBaseline = ah;
    if (elapsedS < RH_EST_WARMUP_S) {
        float a = dt / (float)RH_EST_WARMUP_S;
        if (a > 1.0f) a = 1.0f;
        _rhAhBaseline += (ah - _rhAhBaseline) * a;
    }

    // ── Moisture-release proxy ──────────────────────────────────────────────
    float excess = ah - _rhAhBaseline;
    if (excess < 0.0f) excess = 0.0f;

    float prevSmooth = _rhExcessSmooth;
    float alpha      = dt / (RH_EST_SMOOTH_TAU_S + dt);
    _rhExcessSmooth += (excess - _rhExcessSmooth) * alpha;

    float dExcessPerMin = (dt > 0.0f) ? ((_rhExcessSmooth - prevSmooth) / dt) * 60.0f
                                      : 0.0f;
    float beta = dt / (RH_EST_TREND_TAU_S + dt);
    _rhExcessTrend += (dExcessPerMin - _rhExcessTrend) * beta;

    // Peak is learned only after the warm-up so start-up transients cannot
    // become the reference.
    if (elapsedS >= RH_EST_WARMUP_S && _rhExcessSmooth > _rhExcessPeak) {
        _rhExcessPeak = _rhExcessSmooth;
    }

    // ── Raw progress from the falling-rate curve ────────────────────────────
    if (elapsedS >= RH_EST_WARMUP_S && _rhExcessPeak >= RH_EST_MIN_PEAK_AH) {
        float ratio = _rhExcessSmooth / _rhExcessPeak;
        ratio = rhClampF(ratio, 0.0f, 1.0f);
        _rhRawProgress = (1.0f - ratio) * 100.0f;
    } else {
        _rhRawProgress = 0.0f;
    }

    // ── Adjust raw progress to continue from the load-cell progress ─────────
    if (_rhActive) {
        if (_rhRefRaw >= 99.5f) {
            _rhProgress = 100.0f;
        } else {
            float span = 100.0f - _rhRefRaw;
            float adjusted = _rhOffsetProgress;
            if (span > 0.01f) {
                adjusted += (_rhRawProgress - _rhRefRaw) *
                            (100.0f - _rhOffsetProgress) / span;
            }
            adjusted = rhClampF(adjusted, _rhOffsetProgress, 100.0f);
            if (adjusted > _rhProgress) _rhProgress = adjusted;   // monotonic
        }

        float scale = (_rhTargetWlPct > 0.0f) ? _rhTargetWlPct : 100.0f;
        _rhWaterLossPct = _rhProgress / 100.0f * scale;
    }

    // ── Drying status ───────────────────────────────────────────────────────
    if (elapsedS < RH_EST_WARMUP_S || _rhExcessPeak < RH_EST_MIN_PEAK_AH) {
        _rhStatus = RH_STATUS_HEATING;
    } else if (_rhProgress >= RH_EST_DRY_PROGRESS_PCT &&
               fabsf(_rhExcessTrend) <= RH_EST_DRY_TREND_AH_PER_MIN) {
        _rhStatus = RH_STATUS_DRY;
    } else if (_rhProgress >= RH_EST_PLATEAU_PROGRESS_PCT) {
        _rhStatus = RH_STATUS_PLATEAU;
    } else {
        _rhStatus = RH_STATUS_DRYING;
    }

    // ── RH-based EDT: refresh ONLY every 10 minutes ─────────────────────────
    if (_rhActive && (now - _rhLastEdtMs) >= RH_EST_EDT_UPDATE_MS) {
        float dtSec = (now - _rhPrevEdtMs) / 1000.0f;
        float dP    = _rhProgress - _rhEdtPrevProgress;

        if (_rhProgress >= 99.5f) {
            _rhEdt = 0;                                  // "none remaining"
        } else if (dtSec > 1.0f && dP >= RH_EST_MIN_EDT_DELTA_PCT) {
            float rate = dP / dtSec;                     // %/s
            if (rate > 1e-7f) {
                float edt = (100.0f - _rhProgress) / rate;
                edt = rhClampF(edt, 0.0f, (float)RH_EST_EDT_MAX_S);
                _rhEdt = (uint32_t)edt;
                Serial.printf("[RH] EDT refreshed: progress %.1f %%, rate %.3f %%/min, "
                              "EDT %lu s\n",
                              _rhProgress, rate * 60.0f, (unsigned long)_rhEdt);
            }
        }
        // If there was not enough progress change, keep the previous EDT.

        _rhEdtPrevProgress = _rhProgress;
        _rhPrevEdtMs       = now;
        _rhLastEdtMs       = now;
    }
}

// ── Getters used by DRYER_STATE.h / ESP-NOW status ──────────────────────────
static bool     rhIsActive()       { return _rhActive; }
static bool     rhIsValid()        { return _rhValid; }
static float    rhGetProgress()    { return _rhProgress; }
static float    rhGetWaterLoss()   { return _rhWaterLossPct; }
static uint8_t  rhGetStatus()      { return _rhStatus; }
static uint32_t rhGetEdt()         { return _rhEdt; }
static float    rhGetRawProgress() { return _rhRawProgress; }

// Used only when restoring a persisted fallback session: seeds the reported
// estimate with the exact value that was saved, before the next RH refresh.
static void rhSetWaterLoss(float wlPct) {
    _rhWaterLossPct = rhClampF(wlPct, 0.0f, 100.0f);
}

#endif // RH_ESTIMATOR_H
