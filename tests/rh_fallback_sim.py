#!/usr/bin/env python3
"""
Reference-model tests for the RH fallback estimator.

This file is a small, dependency-free Python re-implementation of the math in
`RH_ESTIMATOR.h` and the fallback transition rules in `DRYER_STATE.h`. It does
NOT run the firmware and it does NOT represent real sensor data: the curves are
synthetic, generated only to check invariants (monotonic progress, 10-minute
EDT refresh, 5-zero trigger, 10-sample recovery, divide-by-zero guards).

Run:  python tests/rh_fallback_sim.py
"""

import math

# ── Constants mirrored from RH_ESTIMATOR.h / DRYER_STATE.h ───────────────────
RH_EST_WARMUP_S = 120.0
RH_EST_EDT_UPDATE_S = 600.0          # 10 min
RH_EST_EDT_MAX_S = 604800.0
RH_EST_MIN_PEAK_AH = 0.05
RH_EST_SMOOTH_TAU_S = 60.0
RH_EST_TREND_TAU_S = 180.0
RH_EST_MIN_EDT_DELTA_PCT = 0.20
RH_EST_DRY_PROGRESS_PCT = 92.0
RH_EST_PLATEAU_PROGRESS_PCT = 60.0
RH_EST_DRY_TREND_AH_PER_MIN = 0.01

DRYER_ZERO_EPS_KG = 0.01
DRYER_ZERO_STREAK_TICKS = 5
DRYER_RECOVER_TICKS = 10
DRYER_SENSOR_FAULT_TICKS = 5
DRYER_MAX_LOSS_STEP_PCT = 5.0

RH_STATUS_UNKNOWN = 0
RH_STATUS_HEATING = 1
RH_STATUS_DRYING = 2
RH_STATUS_PLATEAU = 3
RH_STATUS_DRY = 4

WARMUP_S = RH_EST_WARMUP_S
EDT_UPDATE_S = RH_EST_EDT_UPDATE_S
EDT_MAX_S = RH_EST_EDT_MAX_S
MIN_PEAK = RH_EST_MIN_PEAK_AH
SMOOTH_TAU = RH_EST_SMOOTH_TAU_S
TREND_TAU = RH_EST_TREND_TAU_S
MIN_EDT_DELTA = RH_EST_MIN_EDT_DELTA_PCT
DRY_PROGRESS = RH_EST_DRY_PROGRESS_PCT
PLATEAU_PROGRESS = RH_EST_PLATEAU_PROGRESS_PCT
DRY_TREND = RH_EST_DRY_TREND_AH_PER_MIN


def clamp(v, lo, hi):
    if not math.isfinite(v):
        return lo
    return max(lo, min(hi, v))


def absolute_humidity(temp_c, rh_pct):
    """Magnus formula, g/m³ (same as rhAbsoluteHumidity())."""
    if not math.isfinite(temp_c) or not math.isfinite(rh_pct):
        return float("nan")
    if temp_c < -40.0 or temp_c > 125.0:
        return float("nan")
    rh_pct = clamp(rh_pct, 0.0, 100.0)
    es = 6.112 * math.exp(17.62 * temp_c / (243.12 + temp_c))
    e = (rh_pct / 100.0) * es
    return 216.7 * e / (273.15 + temp_c)


def rh_from_absolute_humidity(temp_c, ah):
    """Inverse of the Magnus formula (used only to synthesize test curves)."""
    es = 6.112 * math.exp(17.62 * temp_c / (243.12 + temp_c))
    e = ah * (273.15 + temp_c) / 216.7
    return clamp(100.0 * e / es, 0.0, 100.0)


class Estimator:
    """Port of RH_ESTIMATOR.h. Time is in seconds (firmware uses millis)."""

    def __init__(self):
        self.session_start = 0.0
        self.last_t = 0.0
        self.baseline = float("nan")
        self.smooth = 0.0
        self.trend = 0.0
        self.peak = 0.0
        self.raw = 0.0
        self.progress = 0.0
        self.offset = 0.0
        self.ref_raw = 0.0
        self.wl = 0.0
        self.target = 0.0
        self.active = False
        self.valid = False
        self.status = RH_STATUS_UNKNOWN
        self.edt = 0.0
        self.edt_prev_progress = 0.0
        self.last_edt_t = 0.0
        self.prev_edt_t = 0.0
        self.edt_refresh_times = []

    def start(self, t):
        self.__init__()
        self.session_start = t
        self.last_t = t
        self.last_edt_t = t
        self.prev_edt_t = t

    def fallback_start(self, t, seed_pct, target_pct):
        self.active = True
        self.offset = clamp(seed_pct, 0.0, 99.0)
        self.progress = self.offset
        self.ref_raw = clamp(self.raw, 0.0, 99.5)
        self.target = clamp(target_pct, 0.0, 100.0)
        self.wl = self.progress / 100.0 * (self.target if self.target > 0 else 100.0)
        self.edt_prev_progress = self.progress
        self.edt = 0.0
        self.last_edt_t = t
        self.prev_edt_t = t

    def fallback_stop(self):
        self.active = False
        self.status = RH_STATUS_UNKNOWN

    def update(self, t, temp_c, rh_pct, sensor_ok=True):
        dt = t - self.last_t
        if dt <= 0:
            dt = 1.0
        if dt > 10.0:
            dt = 10.0
        self.last_t = t

        self.valid = (
            sensor_ok
            and math.isfinite(temp_c)
            and math.isfinite(rh_pct)
            and -40.0 <= temp_c <= 125.0
            and 0.0 <= rh_pct <= 100.0
        )
        if not self.valid:
            self.status = RH_STATUS_UNKNOWN
            return

        ah = absolute_humidity(temp_c, rh_pct)
        if not math.isfinite(ah):
            self.valid = False
            self.status = RH_STATUS_UNKNOWN
            return

        elapsed = t - self.session_start
        if not math.isfinite(self.baseline):
            self.baseline = ah
        if elapsed < WARMUP_S:
            a = min(dt / WARMUP_S, 1.0)
            self.baseline += (ah - self.baseline) * a

        excess = max(0.0, ah - self.baseline)
        prev = self.smooth
        alpha = dt / (SMOOTH_TAU + dt)
        self.smooth += (excess - self.smooth) * alpha
        dex = ((self.smooth - prev) / dt) * 60.0 if dt > 0 else 0.0
        beta = dt / (TREND_TAU + dt)
        self.trend += (dex - self.trend) * beta

        if elapsed >= WARMUP_S and self.smooth > self.peak:
            self.peak = self.smooth

        if elapsed >= WARMUP_S and self.peak >= MIN_PEAK:
            ratio = clamp(self.smooth / self.peak, 0.0, 1.0)
            self.raw = (1.0 - ratio) * 100.0
        else:
            self.raw = 0.0

        if self.active:
            if self.ref_raw >= 99.5:
                self.progress = 100.0
            else:
                span = 100.0 - self.ref_raw
                adjusted = self.offset
                if span > 0.01:
                    adjusted += (self.raw - self.ref_raw) * (
                        (100.0 - self.offset) / span
                    )
                adjusted = clamp(adjusted, self.offset, 100.0)
                if adjusted > self.progress:
                    self.progress = adjusted
            scale = self.target if self.target > 0 else 100.0
            self.wl = self.progress / 100.0 * scale

        if elapsed < WARMUP_S or self.peak < MIN_PEAK:
            self.status = RH_STATUS_HEATING
        elif self.progress >= DRY_PROGRESS and abs(self.trend) <= DRY_TREND:
            self.status = RH_STATUS_DRY
        elif self.progress >= PLATEAU_PROGRESS:
            self.status = RH_STATUS_PLATEAU
        else:
            self.status = RH_STATUS_DRYING

        if self.active and (t - self.last_edt_t) >= EDT_UPDATE_S:
            dt_s = t - self.prev_edt_t
            d_progress = self.progress - self.edt_prev_progress
            if self.progress >= 99.5:
                self.edt = 0.0
            elif dt_s > 1.0 and d_progress >= MIN_EDT_DELTA:
                rate = d_progress / dt_s
                if rate > 1e-7:
                    self.edt = clamp((100.0 - self.progress) / rate, 0.0, EDT_MAX_S)
            # otherwise keep the previous EDT
            self.edt_prev_progress = self.progress
            self.prev_edt_t = t
            self.last_edt_t = t
            self.edt_refresh_times.append(t)


class FallbackMonitor:
    """Port of the zero-streak / recovery rules in DRYER_STATE.h."""

    def __init__(self):
        self.zero_streak = 0
        self.untrusted_ticks = 0
        self.recover_ticks = 0
        self.fallback = False
        self.load_cell_fault = False
        self.initial_weight = 10.0
        self.water_loss = 0.0
        self.events = []

    def tick(self, weight, have_sample):
        trusted = have_sample and (
            self.initial_weight <= 0 or weight >= self.initial_weight * 0.02
        )
        zero = have_sample and weight <= DRYER_ZERO_EPS_KG

        if not trusted:
            self.untrusted_ticks = min(255, self.untrusted_ticks + 1)
            if self.untrusted_ticks >= DRYER_SENSOR_FAULT_TICKS:
                self.load_cell_fault = True

        if zero:
            self.zero_streak = min(255, self.zero_streak + 1)
        elif have_sample:
            self.zero_streak = 0

        if not self.fallback and (
            self.zero_streak >= DRYER_ZERO_STREAK_TICKS or self.load_cell_fault
        ):
            self.fallback = True
            self.load_cell_fault = True
            self.recover_ticks = 0
            self.events.append("fallback_enter")

        if self.fallback:
            if have_sample and weight > DRYER_ZERO_EPS_KG:
                self.recover_ticks = min(255, self.recover_ticks + 1)
            else:
                self.recover_ticks = 0
            if self.recover_ticks >= DRYER_RECOVER_TICKS:
                self.fallback = False
                self.load_cell_fault = False
                self.untrusted_ticks = 0
                self.zero_streak = 0
                self.recover_ticks = 0
                self.water_loss = clamp(
                    (self.initial_weight - weight) / self.initial_weight * 100.0,
                    0.0,
                    100.0,
                )
                self.events.append("fallback_recover")
                return
            return

        if trusted and self.initial_weight > 0:
            loss = clamp(
                (self.initial_weight - weight) / self.initial_weight * 100.0,
                0.0,
                100.0,
            )
            if abs(loss - self.water_loss) <= DRYER_MAX_LOSS_STEP_PCT:
                self.water_loss = loss
                self.untrusted_ticks = 0
                self.load_cell_fault = False


# ── Synthetic drying curve (NOT measurement data) ────────────────────────────
def synthetic_chamber(t, temp_c=40.0):
    """Baseline AH (ambient), rise to a peak, then falling-rate decay."""
    ambient_ah = absolute_humidity(25.0, 50.0)
    peak_excess = 8.0
    if t < WARMUP_S:
        excess = 0.0
    elif t < 600.0:
        excess = peak_excess * (1.0 - math.exp(-(t - WARMUP_S) / 300.0))
    else:
        excess = peak_excess * math.exp(-(t - 600.0) / 1800.0)
    ah = ambient_ah + excess
    return temp_c, rh_from_absolute_humidity(temp_c, ah)


# ── Tests ────────────────────────────────────────────────────────────────────
PASSED = 0
FAILED = 0


def check(name, condition, detail=""):
    global PASSED, FAILED
    if condition:
        PASSED += 1
        print(f"PASS  {name}" + (f"  [{detail}]" if detail else ""))
    else:
        FAILED += 1
        print(f"FAIL  {name}" + (f"  [{detail}]" if detail else ""))


def test_absolute_humidity():
    ah = absolute_humidity(25.0, 50.0)
    check("AH at 25 C / 50 %RH is ~11.5 g/m3", 11.2 <= ah <= 11.8, f"{ah:.3f}")
    ah_hot = absolute_humidity(40.0, 50.0)
    check("AH rises with temperature at constant %RH", ah_hot > ah, f"{ah_hot:.3f}")
    check("AH rejects out-of-range temperature", math.isnan(absolute_humidity(200.0, 50.0)))


def test_zero_streak_triggers_fallback():
    m = FallbackMonitor()
    for i in range(DRYER_ZERO_STREAK_TICKS - 1):
        m.tick(0.0, True)
    check("four zero readings do not trigger fallback", not m.fallback)
    m.tick(0.0, True)
    check("fifth consecutive zero reading triggers fallback", m.fallback)
    check("fallback entry logged exactly once", m.events.count("fallback_enter") == 1)


def test_recovery_needs_10_samples():
    m = FallbackMonitor()
    for _ in range(5):
        m.tick(0.0, True)
    check("fallback active before recovery", m.fallback)
    for _ in range(DRYER_RECOVER_TICKS - 1):
        m.tick(9.5, True)
    check("nine valid samples are not enough", m.fallback)
    m.tick(9.5, True)
    check("tenth valid sample recovers load cell", not m.fallback)
    check("recovery logged", "fallback_recover" in m.events)
    check("water loss re-anchored (5.0 % expected)", abs(m.water_loss - 5.0) < 0.01,
          f"{m.water_loss:.2f}")


def test_seed_and_edt_refresh():
    est = Estimator()
    est.start(0.0)
    # Warm up / learn the curve for 20 minutes (shadow mode).
    for t in range(0, 1201):
        temp, rh = synthetic_chamber(float(t))
        est.update(float(t), temp, rh)

    # Load cell dies at t=1200 with 40 % apparent progress. Seed = 40 %.
    est.fallback_start(1200.0, 40.0, 70.0)
    check("fallback starts at the load-cell seed", abs(est.progress - 40.0) < 0.01,
          f"{est.progress:.2f}")

    last_progress = est.progress
    monotonic = True
    for t in range(1201, 3601):
        temp, rh = synthetic_chamber(float(t))
        est.update(float(t), temp, rh)
        if est.progress + 1e-9 < last_progress:
            monotonic = False
        last_progress = est.progress

    check("RH progress is monotonic while active", monotonic,
          f"{est.progress:.1f} %")
    check("RH progress advanced from seed", est.progress > 55.0,
          f"{est.progress:.1f} %")
    check("water loss estimate uses the target scale",
          abs(est.wl - est.progress / 100.0 * 70.0) < 1e-6,
          f"{est.wl:.1f} % of 70")

    refreshes = est.edt_refresh_times
    check("EDT refreshed on a 10-minute cadence", len(refreshes) >= 3,
          f"{len(refreshes)} refreshes: {refreshes[:5]}")
    gaps_ok = all(
        abs((refreshes[i] - refreshes[i - 1]) - EDT_UPDATE_S) < 1e-6
        for i in range(1, len(refreshes))
    )
    check("every EDT refresh is 600 s apart", gaps_ok)
    check("displayed EDT is a plausible positive duration", est.edt > 0,
          f"{est.edt:.0f} s")


def test_edt_holds_between_refreshes():
    est = Estimator()
    est.start(0.0)
    for t in range(0, 1201):
        temp, rh = synthetic_chamber(float(t))
        est.update(float(t), temp, rh)
    est.fallback_start(1200.0, 20.0, 70.0)

    # Run to the first refresh (t = 1800) and capture the value.
    for t in range(1201, 1801):
        temp, rh = synthetic_chamber(float(t))
        est.update(float(t), temp, rh)
    edt_after_first = est.edt
    check("first refresh produced an EDT", edt_after_first > 0,
          f"{edt_after_first:.0f} s")

    # Any time before the next refresh must keep the same EDT (the firmware
    # copies rhGetEdt() into the status packet every second).
    held = True
    for t in range(1801, 2400):
        temp, rh = synthetic_chamber(float(t))
        est.update(float(t), temp, rh)
        if est.edt != edt_after_first:
            held = False
    check("displayed EDT is held between refreshes", held)


def test_invalid_rh_holds_values():
    est = Estimator()
    est.start(0.0)
    for t in range(0, 601):
        temp, rh = synthetic_chamber(float(t))
        est.update(float(t), temp, rh)
    est.fallback_start(600.0, 30.0, 60.0)
    before_progress = est.progress
    before_wl = est.wl
    est.update(601.0, 40.0, 80.0, sensor_ok=False)
    check("invalid RH sets status UNKNOWN", est.status == RH_STATUS_UNKNOWN)
    check("invalid RH holds progress", est.progress == before_progress)
    check("invalid RH holds water-loss estimate", est.wl == before_wl)
    # No exception / no division by zero on a NaN reading either.
    est.update(602.0, float("nan"), float("nan"))
    check("NaN RH is handled without division by zero", est.progress == before_progress)


def test_zero_target_uses_nominal_scale():
    est = Estimator()
    est.start(0.0)
    for t in range(0, 1201):
        temp, rh = synthetic_chamber(float(t))
        est.update(float(t), temp, rh)
    est.fallback_start(1200.0, 50.0, 0.0)  # target 0 -> nominal 100 % scale
    for t in range(1201, 1801):
        temp, rh = synthetic_chamber(float(t))
        est.update(float(t), temp, rh)
    check("target 0 uses the 100 % nominal scale",
          abs(est.wl - est.progress) < 1e-6, f"wl={est.wl:.1f} progress={est.progress:.1f}")
    check("target 0 never divides by zero", est.progress > 0)


def test_loadcell_jump_guard():
    m = FallbackMonitor()
    m.water_loss = 10.0
    m.tick(9.0, True)   # 10 % loss -> accepted
    check("plausible 0 % step accepted", abs(m.water_loss - 10.0) < 1e-6)
    m.tick(8.0, True)   # 20 % loss -> 10 % jump, rejected
    check("implausible >5 %/tick jump rejected", abs(m.water_loss - 10.0) < 1e-6,
          f"{m.water_loss:.1f}")


def main():
    print("RH fallback reference-model tests (synthetic curves, not measurements)\n")
    test_absolute_humidity()
    test_zero_streak_triggers_fallback()
    test_recovery_needs_10_samples()
    test_seed_and_edt_refresh()
    test_edt_holds_between_refreshes()
    test_invalid_rh_holds_values()
    test_zero_target_uses_nominal_scale()
    test_loadcell_jump_guard()
    print(f"\n{PASSED} passed, {FAILED} failed")
    return 0 if FAILED == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
