#pragma once
// Weekly pace (7 levels) + weekly remainder forecast shared by the firmware and host tests.
// USD is an estimate of unused plan value (monthly fee / 4), not a refund.
// Pure C++11. No Arduino types.

#include <math.h>
#include <stdio.h>
#include <stddef.h>

namespace usage_forecast {

static const double kWeekDays = 7.0;
static const double kPaceInnerPct = 3.0;   // |gap| <= 3 → ON PACE
static const double kPaceOuterPct = 10.0;  // 3 < |gap| <= 10 → GO FASTER/SLOWER; 10..20 → MUCH
static const double kSecPerDay = 86400.0;
static const long kStaleSec = 6L * 3600L;
static const double kWarmupDays = 0.5;     // elapsed < 12h
static const long kMinEpoch = 100000L;

// Plan prices, source order: CLAUDE, CHIHYI, ALSTON, GROK, OLLAMA, AGY C/G, AGY GEM.
// AGY = Google AI Pro (US$19.99/mo, rounded to 20).
// Edit here. Weekly estimate = monthly/4 * rounded forecast remain%.
inline double monthlyPlanUsd(int sourceIndex) {
  switch (sourceIndex) {
    case 0: return 20.0;
    case 1: return 21.0;
    case 2: return 21.0;
    case 3: return 30.0;
    case 4: return 20.0;
    case 5:
    case 6: return 20.0;
    default: return -1.0;
  }
}

inline bool isFiniteNum(double v) { return isfinite(v) != 0; }

inline double clampPct(double v) {
  if (v < 0.0) return 0.0;
  if (v > 100.0) return 100.0;
  return v;
}

// JS Math.round for the non-negative percents this UI displays.
inline int jsRoundNonNeg(double v) {
  if (!isFiniteNum(v) || v <= 0.0) return 0;
  return (int)floor(v + 0.5);
}

// null → negative sentinel. Matches calculateForecastCostUsd, including clamp.
inline double forecastCostUsd(double projectedRemainPct, double monthlyUsd) {
  if (!isFiniteNum(projectedRemainPct) || !isFiniteNum(monthlyUsd) || monthlyUsd < 0.0)
    return -1.0;
  double remaining = clampPct(projectedRemainPct);
  return (monthlyUsd / 4.0) * (double)jsRoundNonNeg(remaining) / 100.0;
}

// Seven-level weekly pace, identical to usage-web calculatePace
// (keyboardMaestro autousage/usage-web/public/analysis.js, commit 4416260).
// Labels tell the user what to do: SLOW (too much left) -> GO FASTER.
enum PaceStatus {
  kPaceUnavailable = 0,  // NO DATA: remain or reset missing/invalid, or no clock
  kPaceNoWeek,           // weekly missing but 5h present (web: 週額度暫缺)
  kPaceReset,            // resetAt <= now: cycle over, no daily budget
  kPaceExtremeSlow,      // gap > +20            GO WAY FASTER
  kPaceVerySlow,         // +10 < gap <= +20     GO MUCH FASTER
  kPaceSlow,             // +3 < gap <= +10      GO FASTER
  kPaceOn,               // -3 <= gap <= +3      ON PACE
  kPaceFast,             // -10 <= gap < -3      GO SLOWER
  kPaceVeryFast,         // -20 <= gap < -10     GO MUCH SLOWER
  kPaceExtremeFast       // gap < -20            GO WAY SLOWER
};

static const double kPaceExtremePct = 20.0;

struct PaceResult {
  PaceStatus status;
  bool hasGap;
  double gapPct;          // remain - ideal; + = used too slowly
  double idealPct;        // 100 * (1 - elapsedRatio)
  bool hasDailyBudget;
  double dailyBudgetPct;  // remain / days left; not set for RESET
};

// remainPct < 0 (firmware "missing" sentinel) or NaN -> NO DATA; > 100 clamps
// like the web clampPercent. Order: NO DATA, RESET, then the seven bands.
// Boundaries fall toward ON PACE (strict > / <), same as the web.
inline PaceResult calculatePace(double remainPct, long resetEpoch, long nowEpoch,
                                double windowDays = kWeekDays) {
  PaceResult r;
  r.status = kPaceUnavailable;
  r.hasGap = false;
  r.gapPct = 0.0;
  r.idealPct = 0.0;
  r.hasDailyBudget = false;
  r.dailyBudgetPct = 0.0;
  if (!isFiniteNum(remainPct) || remainPct < 0.0) return r;
  if (resetEpoch <= kMinEpoch || nowEpoch <= kMinEpoch) return r;
  if (!isFiniteNum(windowDays) || windowDays <= 0.0) return r;
  double remain = clampPct(remainPct);
  if (resetEpoch <= nowEpoch) {
    r.status = kPaceReset;
    return r;
  }
  double windowSec = windowDays * kSecPerDay;
  double elapsed = ((double)nowEpoch - ((double)resetEpoch - windowSec)) / windowSec;
  if (elapsed < 0.0) elapsed = 0.0;
  if (elapsed > 1.0) elapsed = 1.0;
  double ideal = 100.0 * (1.0 - elapsed);
  double gap = remain - ideal;
  r.hasGap = true;
  r.gapPct = gap;
  r.idealPct = ideal;
  r.hasDailyBudget = true;
  r.dailyBudgetPct = remain / ((double)((long long)resetEpoch - (long long)nowEpoch) / kSecPerDay);
  if (gap > kPaceExtremePct) r.status = kPaceExtremeSlow;
  else if (gap > kPaceOuterPct) r.status = kPaceVerySlow;
  else if (gap > kPaceInnerPct) r.status = kPaceSlow;
  else if (gap < -kPaceExtremePct) r.status = kPaceExtremeFast;
  else if (gap < -kPaceOuterPct) r.status = kPaceVeryFast;
  else if (gap < -kPaceInnerPct) r.status = kPaceFast;
  else r.status = kPaceOn;
  return r;
}

// Per-source wrapper: weekly missing while 5h exists reads NO WEEK, like the
// web card badge. Both missing stays NO DATA.
inline PaceResult sourcePace(double remainWeek, double remain5h, long resetEpoch, long nowEpoch) {
  PaceResult r = calculatePace(remainWeek, resetEpoch, nowEpoch);
  bool weekMissing = !isFiniteNum(remainWeek) || remainWeek < 0.0;
  if (weekMissing && isFiniteNum(remain5h) && remain5h >= 0.0) r.status = kPaceNoWeek;
  return r;
}

// Full English label, identical to usage-web LABELS. Longest = 14 chars.
inline const char* paceLabel(PaceStatus status) {
  switch (status) {
    case kPaceExtremeSlow: return "GO WAY FASTER";
    case kPaceVerySlow: return "GO MUCH FASTER";
    case kPaceSlow: return "GO FASTER";
    case kPaceOn: return "ON PACE";
    case kPaceFast: return "GO SLOWER";
    case kPaceVeryFast: return "GO MUCH SLOWER";
    case kPaceExtremeFast: return "GO WAY SLOWER";
    case kPaceReset: return "RESET";
    case kPaceNoWeek: return "NO WEEK";
    default: return "NO DATA";
  }
}

// Fixed short codes for the narrow P1 PACE column (documented in
// docs/ui-and-data.md). + = use more, - = use less.
inline const char* paceShort(PaceStatus status) {
  switch (status) {
    case kPaceExtremeSlow: return "GO FAST+++";
    case kPaceVerySlow: return "GO FAST++";
    case kPaceSlow: return "GO FAST+";
    case kPaceOn: return "ON PACE";
    case kPaceFast: return "GO SLOW-";
    case kPaceVeryFast: return "GO SLOW--";
    case kPaceExtremeFast: return "GO SLOW---";
    case kPaceReset: return "RESET";
    case kPaceNoWeek: return "NO WEEK";
    default: return "NO DATA";
  }
}

// usage-web status key, for Serial logs.
inline const char* paceKey(PaceStatus status) {
  switch (status) {
    case kPaceExtremeSlow: return "extreme-slow";
    case kPaceVerySlow: return "very-slow";
    case kPaceSlow: return "slow";
    case kPaceOn: return "ok";
    case kPaceFast: return "fast";
    case kPaceVeryFast: return "very-fast";
    case kPaceExtremeFast: return "extreme-fast";
    case kPaceReset: return "reset";
    case kPaceNoWeek: return "no-week";
    default: return "unavailable";
  }
}

// The two extremes get a reverse-video badge (web: solid fill).
inline bool paceIsExtreme(PaceStatus status) {
  return status == kPaceExtremeSlow || status == kPaceExtremeFast;
}

// Positive days until reset, 0 if the reset is due, -1 if the clock or reset is unusable.
inline double daysUntilReset(long resetEpoch, long nowEpoch) {
  if (resetEpoch <= kMinEpoch || nowEpoch <= kMinEpoch) return -1.0;
  if (resetEpoch <= nowEpoch) return 0.0;
  return (double)((long long)resetEpoch - (long long)nowEpoch) / kSecPerDay;
}

enum ForecastStatus {
  kFcLeft = 0,
  kFcEarly,
  kFcNearReset,
  kFcUsedUp,
  kFcWarmup,
  kFcWaitReset,
  kFcStale,
  kFcFuture,
  kFcNoSnap,
  kFcNoClock,
  kFcBadWeek,
  kFcNoData,
  kFcSourceFail,
  kFcMissing
};

struct ForecastInput {
  double remainPct;
  long resetEpoch;
  long observedEpoch;
  long nowEpoch;
  double monthlyUsd;
  bool present;
  bool ok;
};

struct ForecastResult {
  ForecastStatus status;
  bool hasProjection;  // true only when a remainder or early-day figure is real
  double daysLeft;
  double elapsedDays;
  double dailyUsedPct;
  double projectedRemainPct;
  double earlyDays;
  int displayRemainPct;
  double costUsd;
};

inline ForecastResult blankForecast(ForecastStatus status) {
  ForecastResult r;
  r.status = status;
  r.hasProjection = false;
  r.daysLeft = 0.0;
  r.elapsedDays = 0.0;
  r.dailyUsedPct = 0.0;
  r.projectedRemainPct = 0.0;
  r.earlyDays = 0.0;
  r.displayRemainPct = 0;
  r.costUsd = -1.0;
  return r;
}

// Anchor d/e/v/P to the snapshot, not the device clock.
// d=(reset-observed)/86400, e=7-d, v=(100-R)/e, P=R-v*d.
// v==0 skips the division and leaves P=R (100 at reset).
// Degraded statuses never set hasProjection.
inline ForecastResult forecastWeekly(const ForecastInput& in) {
  if (!in.present) return blankForecast(kFcMissing);
  if (!in.ok) return blankForecast(kFcSourceFail);
  if (in.nowEpoch <= kMinEpoch) return blankForecast(kFcNoClock);
  if (!isFiniteNum(in.remainPct) || in.remainPct < 0.0 || in.remainPct > 100.0
      || in.resetEpoch <= kMinEpoch) {
    return blankForecast(kFcNoData);
  }
  if (in.observedEpoch <= kMinEpoch) return blankForecast(kFcNoSnap);
  if (in.resetEpoch <= in.nowEpoch) return blankForecast(kFcWaitReset);
  if (in.observedEpoch > in.nowEpoch) return blankForecast(kFcFuture);
  if ((long long)in.nowEpoch - (long long)in.observedEpoch > (long long)kStaleSec)
    return blankForecast(kFcStale);

  double d = (double)((long long)in.resetEpoch - (long long)in.observedEpoch) / kSecPerDay;
  double e = kWeekDays - d;
  ForecastResult r = blankForecast(kFcBadWeek);
  r.daysLeft = d;
  r.elapsedDays = e;
  if (e < 0.0 || e >= kWeekDays) return r;
  if (in.remainPct == 0.0) {
    r.status = kFcUsedUp;
    return r;
  }
  if (e < kWarmupDays) {
    r.status = kFcWarmup;
    return r;
  }

  double used = 100.0 - in.remainPct;
  double v = (used == 0.0) ? 0.0 : used / e;
  double p = in.remainPct - v * d;
  // Fused multiply/subtract can leave an exact zero a few ulps negative.
  // Do not turn an exactly-on-budget week into an early-exhaustion forecast.
  if (fabs(p) < 1e-9) p = 0.0;
  r.dailyUsedPct = v;
  r.projectedRemainPct = p;
  if (p < 0.0) {
    if (v == 0.0) {
      r.status = kFcNearReset;
      return r;
    }
    r.earlyDays = d - in.remainPct / v;
    r.hasProjection = true;
    r.status = (r.earlyDays < 0.1) ? kFcNearReset : kFcEarly;
    return r;
  }
  r.hasProjection = true;
  r.status = kFcLeft;
  r.displayRemainPct = jsRoundNonNeg(clampPct(p));
  r.costUsd = forecastCostUsd(p, in.monthlyUsd);
  return r;
}

inline void formatForecast(char* out, size_t n, const ForecastResult& r) {
  if (!out || n == 0) return;
  switch (r.status) {
    case kFcLeft:
      if (r.costUsd < 0.0) snprintf(out, n, "LEFT %d%%", r.displayRemainPct);
      else snprintf(out, n, "LEFT %d%% ~$%.2f", r.displayRemainPct, r.costUsd);
      break;
    case kFcEarly:
      snprintf(out, n, "EARLY %.1fD", r.earlyDays);
      break;
    case kFcNearReset: snprintf(out, n, "NEAR RST"); break;
    case kFcUsedUp: snprintf(out, n, "USED UP"); break;
    case kFcWarmup: snprintf(out, n, "WARMUP"); break;
    case kFcWaitReset: snprintf(out, n, "WAIT RST"); break;
    case kFcStale: snprintf(out, n, "STALE"); break;
    case kFcFuture: snprintf(out, n, "FUTURE"); break;
    case kFcNoSnap: snprintf(out, n, "NO SNAP"); break;
    case kFcNoClock: snprintf(out, n, "NO CLOCK"); break;
    case kFcBadWeek: snprintf(out, n, "BAD WEEK"); break;
    case kFcSourceFail: snprintf(out, n, "SRC FAIL"); break;
    case kFcMissing: snprintf(out, n, "MISSING"); break;
    default: snprintf(out, n, "NO DATA"); break;
  }
}

}  // namespace usage_forecast
