/*
 * aiusage_home — AI week-remain dashboard on Waveshare ESP32-S3-RLCD-4.2
 *
 * Data: GET https://aiusage.apps.qianyinexus.com/data?days=11 (last 11d only)
 *   Cloud SQLite (persistent volume) fed by local usage-history.db via upsert.
 *   If /data returns 0 points, firmware attempts POST /trigger, then re-fetches.
 *   Contabo /trigger requires Basic Auth; no credentials are sent (expected 401).
 *   The payload is scanned as a byte stream and never buffered whole: it has
 *   outgrown internal RAM (686 KB by 2026-08-30), which crashed the WiFi PHY
 *   timer alloc with ESP_ERR_NO_MEM. Only the last point + the 10d trend grid
 *   are kept.
 *   Requests Accept-Encoding: gzip (~26 KB on wire vs ~710 KB raw) and streams
 *   through ESP32-S3 ROM miniz tinfl (32 KB PSRAM ring dict) into scanFeed(),
 *   falling back to identity if the server responds uncompressed.
 * remain% = 100 - used_weekly_pct  (same as aiusage-web / Telegram)
 *
 * Pages (auto every 5m; short-press BOOT advances + resets timer):
 *   P0       — Claude 10d remain% chart (boot page; KEY jumps here)
 *   P1       — QUOTA OVERVIEW: seven rows, weekly and 5h balances/resets, weekly pace
 *   P2-P7    — Alston, Grok, Chihyi, AGY Gem, AGY C/G, Ollama charts
 *   P8 Trend — seven weekly series
 * Power: poll cloud every 15m then WiFi OFF; redraw only when minute changes.
 *   Polls run in a background FreeRTOS task: BOOT stays responsive mid-poll,
 *   screen shows SYNC while fetching and UPD for 1s after new data lands.
 * Long-press BOOT 3s → WiFi setup portal (AIUsage-RLCD); queued if a poll runs.
 * Short-press KEY (GPIO18) → jump straight to P0 (Claude 10d chart).
 *
 * Board: ESP32S3 Dev Module | CDC On Boot | Huge APP | Flash 16MB | OPI PSRAM
 * Display: ST7305 SPI SCK=11 MOSI=12 DC=5 CS=40 RST=41  (U8G2_R1 = 400x300)
 */

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <U8g2lib.h>
#include <SPI.h>
#include <time.h>
#include <string.h>
#include <stdlib.h>
#include <esp_heap_caps.h>
#include "miniz.h"
#include <WiFiManager.h>

#if __has_include("secrets.h")
#include "secrets.h"
#else
#define WIFI_SSID ""
#define WIFI_PASS ""
#endif

// ---- pins ----
#define RLCD_SCK  11
#define RLCD_MOSI 12
#define RLCD_DC   5
#define RLCD_CS   40
#define RLCD_RST  41
#define BAT_ADC_PIN 4
#define BTN_BOOT  0
#define BTN_KEY   18   // KEY: active-low, short press jumps straight to P2

#define W 400
#define H 300
#define N_SOURCES 7
#define PAGE_COUNT 9
// Page → view map (display order). Values >= 0 are a source index into
// SRC_KEYS (single-source 10d chart); negatives are the shared views.
#define VIEW_TREND    (-1)
#define VIEW_COMBINED (-2)
static const int8_t PAGE_VIEW[PAGE_COUNT] = {
  0, VIEW_COMBINED, 2, 3, 1, 6, 5, 4, VIEW_TREND
};
static const int8_t DISPLAY_ORDER[N_SOURCES] = {0, 2, 3, 1, 6, 5, 4};
#define KEY_PAGE 0   // KEY short press jumps to the Claude chart
// Overview pace is the usage-web remaining gap (usage_forecast.h): ±3 ON PACE,
// ±3..±10 SLOW/FAST, strictly beyond ±10 VERY. The source charts keep the slope rings.
// Trend buffer: 20-min grid over the 10d window (720 slots). The stream
// scanner downsamples denser cloud points by keeping the last point of each
// slot, so resets older than ~2 days stay visible as R anchors.
#define TREND_N 720
#define TREND_GRID_SEC (20L * 60L)
#define TREND_WINDOW_SEC (10L * 86400L)
#define MIN_SLOPE_WINDOW_SEC (6L * 3600L)
// Pace ring 1 (inner, historic ±10% relative) and ring 2 (severe, ±20%).
#define SLOPE_TOLERANCE 0.10f
#define SLOPE_TOLERANCE_SEVERE 0.20f
// Reset markers are sparse (a handful per week); no need to scale with TREND_N.
#define TREND_EVENT_MAX 32

// Data link state for the bottom bar (label set in linkLabel()).
enum class LinkState : uint8_t {
  Booting, WifiSetup, Connecting, Online, Offline, HttpError, ParseError, Empty
};

struct SourceUi {
  const char* name;
  char origin[16];
  bool ok;
  bool present;
  float remainWeek;   // 0..100, or -1
  float remain5h;     // 0..100, or -1 if N/A
  long resetWeek;     // epoch, 0 if none
  long reset5h;
};

struct UsageSnapshot {
  bool valid = false;
  int pointCount = 0;
  char ingestShort[20] = "";
  SourceUi src[N_SOURCES] = {
    {"CLAUDE", "", false, false, -1, -1, 0, 0},
    {"CHIHYI", "", false, false, -1, -1, 0, 0},
    {"ALSTON", "", false, false, -1, -1, 0, 0},
    {"GROK",   "", false, false, -1, -1, 0, 0},
    {"OLLAMA", "", false, false, -1, -1, 0, 0},
    {"AGY C/G", "", false, false, -1, -1, 0, 0},
    {"AGY GEM", "", false, false, -1, -1, 0, 0},
  };
  // trend: remain% 0..100, or -1 missing; chronological oldest→newest
  int8_t trend[N_SOURCES][TREND_N];
  long trendTs[TREND_N];
  long trendResetWeek[N_SOURCES][TREND_N];
  int trendN = 0;
  char trendStartLbl[8] = "";
  char trendEndLbl[8] = "";
  long observedEpoch = 0;  // ts_epoch of the latest scanned point; 0 if none
};

#include "usage_scan.h"
#include "usage_forecast.h"

// Data source: cloud SQLite (persistent storage on Contabo), fed by local SQLite upsert.
// GET /data reads from cloud DB; POST /trigger requests a quota query + sync.
// ?days=11: server returns only points within (newest ts_epoch - 11d), ~0.7 MB
// instead of the full ~5.5 MB history. 1 day margin over TREND_WINDOW_SEC; the
// local 10d cutoff in scanFinish() stays as a second guard. Invalid values are
// silently ignored server-side (full history) — see the >2 MB warning below.
static const char* DATA_URL = "https://aiusage.apps.qianyinexus.com/data?days=11";
static const char* TRIGGER_URL = "https://aiusage.apps.qianyinexus.com/trigger";
static const uint32_t POLL_MS = 900000;      // fetch cloud data every 15 minutes
static const uint32_t TRIGGER_RETRY_MS = 8000; // wait for KM→sync round-trip before re-fetch
static const uint32_t RENDER_MS = 60000;     // fallback redraw if NTP not ready
static const uint32_t AUTO_PAGE_MS = 300000; // auto flip every 5 minutes
static const uint32_t LONG_PRESS_MS = 3000;
static const uint32_t UPD_BADGE_MS = 1000;   // UPD badge after manual-flip poll (was 3s)
static const uint32_t WIFI_CONNECT_MS = 20000;

U8G2_ST7305_300X400_F_4W_HW_SPI u8g2(U8G2_R1, RLCD_CS, RLCD_DC, RLCD_RST);

static UsageSnapshot gSnap;
static LinkState gLink = LinkState::Booting;
static int gPage = 0;
static int gBat = -1;
static uint32_t gLastPoll = 0;
static uint32_t gLastRender = 0;
static uint32_t gLastPageChange = 0;  // auto-page timer (reset on BOOT short-press)
static char gLastErr[48] = "";
static int gLastBtn = HIGH;
static int gLastKey = HIGH;
static uint32_t gKeyDownMs = 0;
static uint32_t gBtnDownMs = 0;
static bool gLongPressFired = false;
static int gLastDrawnMinuteKey = -1;  // hour*60+min; skip full redraw if unchanged
static bool gShowUpdateBadge = false;      // true → draw "↻" badge after render
static uint32_t gUpdateBadgeUntil = 0;     // millis() when badge expires
static uint32_t gLastManualFlip = 0;       // millis() of last BOOT short-press; 0 = none pending

// Background poll state (task functions live further down, near pollData).
// gSnap is written only by the loop thread under gPollMutex when publishing
// a finished poll; the poll task accumulates into gPollCtx->snap instead.
static SemaphoreHandle_t gPollMutex = nullptr;  // guards gSnap publish
static volatile bool gPollBusy = false;          // 1 while poll task runs
static volatile bool gPollResultReady = false;   // poll task finished; result staged
static volatile bool gPollResultOk = false;      // staged result is good
static volatile bool gPollResultNotModified = false; // 304: success, do not publish
static bool gPollConsumedNotModified = false;        // loop thread: this result was 304
static volatile bool gPollResultShowUpd = false; // show 1s UPD badge after publish
static volatile bool gPortalPending = false;    // long-press deferred until poll done
// Loop copies gSnap.valid here before the poll task starts. The task does not
// read gSnap for this: If-None-Match is sent only after a frame was published,
// so a 304 cannot freeze the panel on an empty boot screen.
static volatile bool gPollAllowConditional = false;
// Last accepted /data validator, verbatim (weak ETag includes the W/ prefix).
// Poll task only. RAM, not flash: reboot refetches instead of 304-ing into nothing.
static char gDataETag[96] = "";

// FetchResult is one GET. PollOutcome is the whole poll, including the
// 0-point trigger retry. NotModified must not publish ctx.snap.
enum class FetchResult : uint8_t { Fail, Ok, NotModified };
enum class PollOutcome : uint8_t { Fail, Publish, NotModified };

static void render();  // forward
static void drawUpdateBadge();
static bool haveLocalTime(struct tm* t);
static bool ensureWifi(uint32_t timeoutMs = WIFI_CONNECT_MS);
static void radioOff();
static void startWifiPortal();             // defined near the poll task
static bool startPollAsync(bool showUpd);  // background poll kickoff
static PollOutcome pollData(ScanCtx& ctx); // runs on the poll task
void scanCtxReset(ScanCtx& ctx);           // usage_scan.h contract

struct TrendResetEvent {
  long time;
  long due;
  int beforeRemain;
  int afterRemain;
  bool confirmed;
};

static TrendResetEvent gTrendEvents[TREND_EVENT_MAX];
static int gTrendEventN = 0;

static void noteDrawnMinute() {
  struct tm t;
  if (haveLocalTime(&t)) gLastDrawnMinuteKey = t.tm_hour * 60 + t.tm_min;
}

static bool minuteChanged() {
  struct tm t;
  if (!haveLocalTime(&t)) return false;
  int key = t.tm_hour * 60 + t.tm_min;
  if (key == gLastDrawnMinuteKey) return false;
  gLastDrawnMinuteKey = key;
  return true;
}

static void showPage(uint32_t now, int page, const char* reason) {
  gPage = page % PAGE_COUNT;
  gLastPageChange = now;
  gLastRender = now;
  Serial.printf("page → P%d (%s)\n", gPage, reason);
  render();
  noteDrawnMinute();
}

static void advancePage(uint32_t now, const char* reason) {
  gPage = (gPage + 1) % PAGE_COUNT;
  gLastPageChange = now;
  gLastRender = now;
  Serial.printf("page → P%d (%s)\n", gPage, reason);
  render();
  noteDrawnMinute();
}

// ---- helpers ----
static void strRight(int rx, int y, const char* s) {
  u8g2.drawStr(rx - u8g2.getStrWidth(s), y, s);
}

static void strCenter(int cx, int y, const char* s) {
  u8g2.drawStr(cx - u8g2.getStrWidth(s) / 2, y, s);
}

static int readBatteryPct() {
  long sum = 0;
  int n = 0;
  for (int i = 0; i < 8; i++) {
    int mv = analogReadMilliVolts(BAT_ADC_PIN);
    if (mv > 0) { sum += mv; n++; }
    delay(2);
  }
  if (n == 0) return gBat;
  int mv = (int)(sum / n) * 3;
  if (mv < 2500 || mv > 4600) return gBat;
  float v = mv / 1000.0f;
  int pct = (v < 3.0f) ? 0 : (v > 4.12f ? 100 : (int)round((v - 3.0f) / 1.12f * 100.0f));
  if (gBat >= 0 && abs(pct - gBat) < 2) return gBat;
  return pct;
}

static void drawBatteryRight(int rx, int yTop, int pct) {
  if (pct < 0 || pct > 100) return;
  char b[8];
  snprintf(b, sizeof(b), "%d%%", pct);
  u8g2.setFont(u8g2_font_6x13_tf);
  int total = 24 + 4 + u8g2.getStrWidth(b);
  int bx = rx - total;
  u8g2.drawFrame(bx, yTop, 22, 11);
  u8g2.drawBox(bx + 22, yTop + 3, 2, 5);
  int fw = (int)round(pct / 100.0 * 18);
  if (fw > 0) u8g2.drawBox(bx + 2, yTop + 2, fw, 7);
  u8g2.drawStr(bx + 28, yTop + 10, b);
}

static bool haveLocalTime(struct tm* t) {
  if (!getLocalTime(t, 50)) return false;
  return t->tm_year > 120;
}

static void fmtReset(long resetUnix, char* out, size_t n) {
  if (resetUnix <= 0) {
    snprintf(out, n, "--");
    return;
  }
  time_t now = time(nullptr);
  if (now < 100000) {
    snprintf(out, n, "--");
    return;
  }
  long s = (long)(resetUnix - (long)now);
  if (s <= 0) {
    snprintf(out, n, "now");
    return;
  }
  if (s < 3600) snprintf(out, n, "%ldm", s / 60);
  else if (s < 86400) snprintf(out, n, "%ldh %ldm", s / 3600, (s % 3600) / 60);
  else snprintf(out, n, "%ldd %ldh", s / 86400, (s % 86400) / 3600);
}

// Days until reset (fractional). -1 if unknown.
static float daysUntil(long resetUnix) {
  if (resetUnix <= 0) return -1.0f;
  time_t now = time(nullptr);
  if (now < 100000) return -1.0f;
  long s = resetUnix - (long)now;
  if (s <= 0) return 0.0f;
  return (float)s / 86400.0f;
}

// Suggested 24h spend % = week remain% / days left. -1 if N/A.
static float dailyBudgetPct(const SourceUi& s) {
  if (!s.present || !s.ok || s.remainWeek < 0.0f || s.resetWeek <= 0) return -1.0f;
  float d = daysUntil(s.resetWeek);
  if (d < 0.0f) return -1.0f;
  if (d < 0.05f) d = 0.05f;  // avoid explode near reset
  return s.remainWeek / d;
}

// Overview pace vs the 7-day ideal remainder. SLOW = more left than the ideal line.
// D stays week-remain / days-left (dailyBudgetPct). Reset already due → RESET.
static const char* combinedPace(const SourceUi& s) {
  if (!s.present || !s.ok || s.remainWeek < 0.0f || s.resetWeek <= 0) return "--";
  time_t now = time(nullptr);
  double days = usage_forecast::daysUntilReset(s.resetWeek, (long)now);
  if (days < 0.0) return "--";
  usage_forecast::PaceResult pace = usage_forecast::classifyPace(s.remainWeek, days);
  return usage_forecast::paceText(pace.status);
}

static usage_forecast::ForecastResult combinedForecast(int sourceIndex, long nowEpoch) {
  const SourceUi& s = gSnap.src[sourceIndex];
  usage_forecast::ForecastInput in = {
    s.remainWeek, s.resetWeek, gSnap.observedEpoch, nowEpoch,
    usage_forecast::monthlyPlanUsd(sourceIndex), s.present, s.ok
  };
  return usage_forecast::forecastWeekly(in);
}

static void logCombinedForecasts() {
  long nowEpoch = (long)time(nullptr);
  for (int i = 0; i < N_SOURCES; i++) {
    char prediction[32];
    usage_forecast::formatForecast(prediction, sizeof(prediction), combinedForecast(i, nowEpoch));
    Serial.printf("P0 %s: remain=%.1f pace=%s forecast=%s observed=%ld\n",
                  gSnap.src[i].name, gSnap.src[i].remainWeek,
                  combinedPace(gSnap.src[i]), prediction, gSnap.observedEpoch);
  }
}

static void shortOrigin(const char* origin, char* out, size_t n) {
  if (!origin || !origin[0]) { out[0] = 0; return; }
  if (strstr(origin, "oauth")) snprintf(out, n, "oauth");
  else if (strstr(origin, "app-server")) snprintf(out, n, "app-server");
  else if (strstr(origin, "billing")) snprintf(out, n, "billing");
  else if (strstr(origin, "cookie")) snprintf(out, n, "cookie");
  else if (strstr(origin, "cli")) snprintf(out, n, "cli");
  else {
    snprintf(out, n, "%.12s", origin);
  }
}

static void shortIngest(const char* iso, char* out, size_t n) {
  if (!iso || !iso[0]) { snprintf(out, n, "--"); return; }
  const char* t = strchr(iso, 'T');
  if (t && strlen(t) >= 6) {
    snprintf(out, n, "%.5s", t + 1);
    return;
  }
  snprintf(out, n, "%.16s", iso);
}

static void labelFromIsoOrEpoch(const char* iso, long epoch, char* out, size_t n) {
  if (iso && iso[0] && strlen(iso) >= 10) {
    snprintf(out, n, "%.2s/%.2s", iso + 5, iso + 8);
    return;
  }
  if (epoch > 100000) {
    time_t t = (time_t)epoch;
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(out, n, "%m/%d", &tm);
    return;
  }
  snprintf(out, n, "--");
}

static float remainFromUsed(float used) {
  float rem = 100.0f - used;
  if (rem < 0) rem = 0;
  if (rem > 100) rem = 100;
  return rem;
}

static const char* linkLabel(LinkState s) {
  switch (s) {
    case LinkState::Booting: return "boot";
    case LinkState::WifiSetup: return "setup";
    case LinkState::Connecting: return "wifi...";
    case LinkState::Online:
      // After poll we turn radio off; still show last-good data as idle.
      return (WiFi.status() == WL_CONNECTED) ? "live" : "idle";
    case LinkState::Offline: return "offline";
    case LinkState::HttpError: return "http err";
    case LinkState::ParseError: return "parse";
    case LinkState::Empty: return "no data";
    default: return "?";
  }
}

// ---- streaming scan of /data ----
// The cloud payload grows unboundedly (full history; 686 KB and rising as of
// 2026-08-30). http.getString() materialized it in internal RAM, exhausted the
// heap, and crashed the WiFi PHY timer alloc (ESP_ERR_NO_MEM in
// phy_track_pll_init) → reboot loop with the screen stuck on "no data". We now
// feed bytes from the HTTP stream through a scanner that keeps only what the
// UI needs: the last point's per-source values and the 10d trend buffer.
// Host-verified against the live payload: all 1039 points, every field
// identical to the previous full-JSON parse.
static const char* SRC_KEYS[N_SOURCES] = {"claude", "codex:chihyi", "codex:Alston", "grok", "ollama", "agy", "agy:gemini"};

static void scanRingPush(ScanCtx& ctx, const TrendSlot& s) {
  if (ctx.ringN < TREND_N) {
    ctx.ring[(ctx.ringHead + ctx.ringN) % TREND_N] = s;
    ctx.ringN++;
  } else {
    ctx.ring[ctx.ringHead] = s;
    ctx.ringHead = (ctx.ringHead + 1) % TREND_N;
  }
}

static bool sourceScanOk(const ScanPoint& p, int i) {
  if (p.hasError[i]) return false;
  if (p.hasOk[i]) return !p.okFalse[i];
  return p.hasWeekly[i] || p.has5h[i];
}

static void scanPushSlot(ScanCtx& ctx, const ScanPoint& p) {
  if (!p.hasEpoch || p.epoch <= 100000) return;
  TrendSlot s;
  s.epoch = p.epoch;
  s.md[0] = 0;
  if (p.iso[0] && strlen(p.iso) >= 10)
    snprintf(s.md, sizeof(s.md), "%.2s/%.2s", p.iso + 5, p.iso + 8);
  for (int i = 0; i < N_SOURCES; i++) {
    s.remain[i] = -1;
    s.resetWeek[i] = 0;
    if (!p.present[i] || !sourceScanOk(p, i) || !p.hasWeekly[i]) continue;
    s.remain[i] = (int8_t)(remainFromUsed(p.weekly[i]) + 0.5f);
    s.resetWeek[i] = p.resetWeek[i];
  }
  scanRingPush(ctx, s);
}

static void scanApplyPoint(ScanCtx& ctx) {
  ScanState& st = ctx.st;
  st.last = st.pt;
  st.pointCount++;
  if (!st.pt.hasEpoch || st.pt.epoch <= 100000) return;
  long slot = st.pt.epoch / TREND_GRID_SEC;
  if (st.slotHas && slot == st.slotNo) {
    st.slotPt = st.pt;
    return;
  }
  if (st.slotHas) scanPushSlot(ctx, st.slotPt);
  st.slotHas = true;
  st.slotNo = slot;
  st.slotPt = st.pt;
}

static void scanApplyStringValue(ScanCtx& ctx, const char* s) {
  ScanState& st = ctx.st;
  if (st.inPoint && st.depth == st.pointDepth && !strcmp(st.valueKey, "ts")) {
    strncpy(st.pt.iso, s, sizeof(st.pt.iso) - 1);
    st.pt.iso[sizeof(st.pt.iso) - 1] = 0;
  } else if (st.depth == 1 && !ctx.seenIngest
             && (!strcmp(st.valueKey, "last_ingest_at") || !strcmp(st.valueKey, "exported_at"))) {
    shortIngest(s, ctx.ingestShort, sizeof(ctx.ingestShort));
    ctx.seenIngest = true;
  } else if (st.sourcesDepth >= 0 && st.depth == st.sourcesDepth + 1 && st.srcIdx >= 0) {
    if (!strcmp(st.valueKey, "origin")) {
      shortOrigin(s, st.pt.origin[st.srcIdx], sizeof(st.pt.origin[0]));
    } else if (!strcmp(st.valueKey, "error")) {
      st.pt.hasError[st.srcIdx] = true;
    }
  }
}

static void scanApplyNumber(ScanState& st, double v) {
  if (st.inPoint && st.depth == st.pointDepth && !strcmp(st.valueKey, "ts_epoch")) {
    st.pt.epoch = (long)v;
    st.pt.hasEpoch = true;
  } else if (st.sourcesDepth >= 0 && st.depth == st.sourcesDepth + 1 && st.srcIdx >= 0) {
    if (!strcmp(st.valueKey, "used_weekly_pct")) {
      st.pt.weekly[st.srcIdx] = (float)v;
      st.pt.hasWeekly[st.srcIdx] = true;
    } else if (!strcmp(st.valueKey, "used_5h_pct")) {
      st.pt.used5h[st.srcIdx] = (float)v;
      st.pt.has5h[st.srcIdx] = true;
    } else if (!strcmp(st.valueKey, "resets_weekly_at")) {
      st.pt.resetWeek[st.srcIdx] = (long)v;
    } else if (!strcmp(st.valueKey, "resets_5h_at")) {
      st.pt.reset5h[st.srcIdx] = (long)v;
    }
  }
}

static void scanApplyLiteral(ScanState& st, const char* tok) {
  if (st.sourcesDepth >= 0 && st.depth == st.sourcesDepth + 1 && st.srcIdx >= 0) {
    if (!strcmp(st.valueKey, "ok")) {
      st.pt.hasOk[st.srcIdx] = true;
      st.pt.okFalse[st.srcIdx] = (strcmp(tok, "false") == 0);
    }
  }
}

static void scanOnColon(ScanState& st) {
  strncpy(st.valueKey, st.pendingKey, sizeof(st.valueKey) - 1);
  st.valueKey[sizeof(st.valueKey) - 1] = 0;
  st.expectKey = false;
  if (st.sourcesDepth >= 0 && st.depth == st.sourcesDepth) {
    st.srcIdx = -1;
    for (int i = 0; i < N_SOURCES; i++) {
      if (!strcmp(st.pendingKey, SRC_KEYS[i])) { st.srcIdx = i; break; }
    }
    if (st.srcIdx >= 0) st.pt.present[st.srcIdx] = true;
  }
}

static void scanFeed(ScanCtx& ctx, char c) {
  ScanState& st = ctx.st;
  switch (st.mode) {
    case 0: {
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') return;
      if (c == '"') { st.mode = 1; st.bufLen = 0; return; }
      if (c == '{') {
        if (st.depth < 31) {
          st.depth++;
          st.nest[st.depth] = 1;
        } else {
          st.depth++;
        }
        st.expectKey = true;
        if (st.pointsDepth >= 0 && st.depth == st.pointsDepth + 1 && !st.inPoint) {
          st.inPoint = true;
          st.pointDepth = st.depth;
          st.pt = ScanPoint();
        } else if (st.inPoint && !strcmp(st.valueKey, "sources")
                   && st.depth == st.pointDepth + 1) {
          st.sourcesDepth = st.depth;
        }
        return;
      }
      if (c == '}') {
        if (st.inPoint && st.depth == st.pointDepth) {
          scanApplyPoint(ctx);
          st.inPoint = false;
          st.pointDepth = -1;
        } else if (st.sourcesDepth >= 0 && st.depth == st.sourcesDepth) {
          st.sourcesDepth = -1;
          st.srcIdx = -1;
        } else if (st.sourcesDepth >= 0 && st.depth == st.sourcesDepth + 1) {
          st.srcIdx = -1;
        }
        if (st.depth > 0) st.depth--;
        st.expectKey = (st.depth > 0 && st.depth < 32 && st.nest[st.depth] == 1);
        return;
      }
      if (c == '[') {
        if (st.depth < 31) {
          st.depth++;
          st.nest[st.depth] = 0;
        } else {
          st.depth++;
        }
        st.expectKey = false;
        if (st.pointsDepth < 0 && !strcmp(st.valueKey, "points"))
          st.pointsDepth = st.depth;
        return;
      }
      if (c == ']') {
        if (st.depth > 0) st.depth--;
        if (st.pointsDepth >= 0 && st.depth < st.pointsDepth) st.pointsDepth = -1;
        st.expectKey = (st.depth > 0 && st.depth < 32 && st.nest[st.depth] == 1);
        return;
      }
      if (c == ':') { scanOnColon(st); return; }
      if (c == ',') {
        st.valueKey[0] = 0;
        st.expectKey = (st.depth > 0 && st.depth < 32 && st.nest[st.depth] == 1);
        return;
      }
      if (c == '-' || (c >= '0' && c <= '9')) {
        st.mode = 4;
        st.bufLen = 0;
        st.buf[st.bufLen++] = c;
        return;
      }
      if (c >= 'a' && c <= 'z') {
        st.mode = 5;
        st.bufLen = 0;
        st.buf[st.bufLen++] = c;
        return;
      }
      return;
    }
    case 1: {
      if (c == '\\') { st.mode = 2; return; }
      if (c == '"') {
        st.mode = 0;
        st.buf[st.bufLen] = 0;
        if (st.expectKey) {
          strncpy(st.pendingKey, st.buf, sizeof(st.pendingKey) - 1);
          st.pendingKey[sizeof(st.pendingKey) - 1] = 0;
        } else {
          scanApplyStringValue(ctx, st.buf);
        }
        return;
      }
      if (st.bufLen < sizeof(st.buf) - 1) st.buf[st.bufLen++] = c;
      return;
    }
    case 2: {
      if (c == 'u') { st.mode = 3; st.uniN = 0; return; }
      st.mode = 1;
      char m = c;
      if (c == 'n') m = '\n';
      else if (c == 't') m = '\t';
      else if (c == 'r') m = '\r';
      if (st.bufLen < sizeof(st.buf) - 1) st.buf[st.bufLen++] = m;
      return;
    }
    case 3: {
      if (st.uniN < 4) st.uniHex[st.uniN++] = c;
      if (st.uniN == 4) {
        st.uniHex[4] = 0;
        long cp = strtol(st.uniHex, nullptr, 16);
        st.mode = 1;
        if (cp > 0 && cp < 128 && st.bufLen < sizeof(st.buf) - 1)
          st.buf[st.bufLen++] = (char)cp;
      }
      return;
    }
    case 4: {
      if (c == ',' || c == '}' || c == ']' || c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        st.mode = 0;
        st.buf[st.bufLen] = 0;
        scanApplyNumber(st, strtod(st.buf, nullptr));
        scanFeed(ctx, c);
        return;
      }
      if (st.bufLen < sizeof(st.buf) - 1) st.buf[st.bufLen++] = c;
      return;
    }
    case 5: {
      if (c == ',' || c == '}' || c == ']' || c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        st.mode = 0;
        st.buf[st.bufLen] = 0;
        scanApplyLiteral(st, st.buf);
        scanFeed(ctx, c);
        return;
      }
      if (st.bufLen < sizeof(st.buf) - 1) st.buf[st.bufLen++] = c;
      return;
    }
  }
}

// Reset the scan workspace for a fresh /data fetch. The staging snapshot is
// re-constructed (placement-new) because the workspace lives in ps_malloc'd
// memory: without this the src[i].name pointers stay garbage from raw PSRAM
// and publishing copies them into gSnap, crashing every %s print / drawStr
// (LoadProhibited in _svfprintf_r). The trend arrays have no member
// initializers, so they are cleared explicitly here.
void scanCtxReset(ScanCtx& ctx) {
  ctx.st = ScanState();
  ctx.ringHead = 0;
  ctx.ringN = 0;
  ctx.seenIngest = false;
  ctx.ingestShort[0] = 0;
  new (&ctx.snap) UsageSnapshot();  // re-run member initializers (name ptrs → literals)
  UsageSnapshot& s = ctx.snap;
  s.valid = false;
  s.pointCount = 0;
  s.trendN = 0;
  s.observedEpoch = 0;
  s.ingestShort[0] = 0;
  for (int i = 0; i < N_SOURCES; i++) {
    s.src[i].ok = false;
    s.src[i].present = false;
    s.src[i].remainWeek = -1;
    s.src[i].remain5h = -1;
    s.src[i].resetWeek = 0;
    s.src[i].reset5h = 0;
    s.src[i].origin[0] = 0;
    for (int j = 0; j < TREND_N; j++) {
      s.trend[i][j] = -1;
      s.trendResetWeek[i][j] = 0;
    }
  }
  for (int j = 0; j < TREND_N; j++) s.trendTs[j] = 0;
  s.trendStartLbl[0] = 0;
  s.trendEndLbl[0] = 0;
}

static void scanFinish(ScanCtx& ctx) {
  ScanState& st = ctx.st;
  UsageSnapshot& snap = ctx.snap;
  if (st.slotHas) scanPushSlot(ctx, st.slotPt);
  snap.pointCount = (int)st.pointCount;
  long lastEp = st.last.epoch;
  long cutoff = (lastEp > 100000) ? lastEp - TREND_WINDOW_SEC : 0;
  int ti = 0;
  for (int i = 0; i < ctx.ringN && ti < TREND_N; i++) {
    const TrendSlot& s = ctx.ring[(ctx.ringHead + i) % TREND_N];
    if (s.epoch < cutoff) continue;
    snap.trendTs[ti] = s.epoch;
    if (ti == 0) {
      if (s.md[0]) snprintf(snap.trendStartLbl, sizeof(snap.trendStartLbl), "%s", s.md);
      else labelFromIsoOrEpoch("", s.epoch, snap.trendStartLbl, sizeof(snap.trendStartLbl));
    }
    if (s.md[0]) snprintf(snap.trendEndLbl, sizeof(snap.trendEndLbl), "%s", s.md);
    else labelFromIsoOrEpoch("", s.epoch, snap.trendEndLbl, sizeof(snap.trendEndLbl));
    for (int k = 0; k < N_SOURCES; k++) {
      snap.trend[k][ti] = s.remain[k];
      snap.trendResetWeek[k][ti] = s.resetWeek[k];
    }
    ti++;
  }
  snap.trendN = ti;

  for (int i = 0; i < N_SOURCES; i++) {
    if (!st.last.present[i]) continue;
    SourceUi& dst = snap.src[i];
    dst.present = true;
    dst.ok = sourceScanOk(st.last, i);
    strncpy(dst.origin, st.last.origin[i], sizeof(dst.origin) - 1);
    dst.origin[sizeof(dst.origin) - 1] = 0;
    if (!dst.ok) continue;
    dst.remainWeek = st.last.hasWeekly[i] ? remainFromUsed(st.last.weekly[i]) : -1.0f;
    dst.remain5h = st.last.has5h[i] ? remainFromUsed(st.last.used5h[i]) : -1.0f;
    dst.resetWeek = st.last.resetWeek[i];
    dst.reset5h = st.last.reset5h[i];
  }
  snap.observedEpoch =
      (st.pointCount > 0 && st.last.hasEpoch && st.last.epoch > 100000) ? st.last.epoch : 0;
  snap.valid = (st.pointCount > 0);
  if (ctx.seenIngest)
    snprintf(snap.ingestShort, sizeof(snap.ingestShort), "%s", ctx.ingestShort);
}

// Stream reader over NetworkClient that handles Content-Length, EOF-terminated,
// and HTTP/1.1 Transfer-Encoding: chunked bodies, with 15s stall detection and
// read timing stats. Small enough for the 8 KB poll-task stack.
struct HttpBodyReader {
  NetworkClient& stream;
  int contentLen;
  bool chunked;
  size_t wireBytes = 0;
  size_t chunkLeft = 0;
  bool chunkFirst = true;
  bool eof = false;
  bool stalled = false;
  bool err = false;
  uint32_t lastData = 0;
  uint32_t readUs = 0;
  uint32_t nReads = 0;
  static const uint32_t STALL_MS = 15000;

  HttpBodyReader(NetworkClient& s, int len, bool isChunked)
      : stream(s), contentLen(len), chunked(isChunked), lastData(millis()) {}

  // Read up to maxLen raw bytes from the underlying stream.
  // Returns >0 bytes read, 0 on EOF, -1 on stall.
  int readRaw(uint8_t* dst, size_t maxLen) {
    while (true) {
      int avail = stream.available();
      if (avail <= 0) {
        if (!stream.connected()) return 0;
        if (millis() - lastData > STALL_MS) { stalled = true; return -1; }
        delay(2);
        continue;
      }
      size_t want = maxLen;
      if ((size_t)avail < want) want = (size_t)avail;
      uint32_t r0 = micros();
      int rd = stream.readBytes((char*)dst, want);
      readUs += micros() - r0;
      nReads++;
      if (rd <= 0) {
        if (!stream.connected()) return 0;
        if (millis() - lastData > STALL_MS) { stalled = true; return -1; }
        continue;
      }
      lastData = millis();
      return rd;
    }
  }

  // Read one raw byte (used only for chunked framing lines).
  int readRawByte(uint8_t& out) {
    return readRaw(&out, 1);
  }

  // Advance to the next HTTP chunk header. Returns 1 if chunkLeft > 0,
  // 0 on terminating 0-length chunk, -1 on stall or malformed framing.
  int nextChunk() {
    uint8_t b = 0;
    if (!chunkFirst) {
      // Consume trailing CRLF after the previous chunk payload.
      for (int i = 0; i < 2; i++) {
        int r = readRawByte(b);
        if (r <= 0) { err = true; return -1; }
        if (b == '\n') break;
      }
    }
    chunkFirst = false;

    char line[24];
    size_t len = 0;
    while (true) {
      int r = readRawByte(b);
      if (r <= 0) { err = true; return -1; }
      if (b == '\n') break;
      if (b == '\r') continue;
      if (len < sizeof(line) - 1) line[len++] = (char)b;
    }
    line[len] = 0;
    // Strip optional chunk extensions (";...").
    char* semi = strchr(line, ';');
    if (semi) *semi = 0;
    if (line[0] == 0) { err = true; return -1; }
    char* endp = nullptr;
    unsigned long sz = strtoul(line, &endp, 16);
    if (endp == line) { err = true; return -1; }
    if (sz == 0) {
      eof = true;
      return 0;
    }
    chunkLeft = (size_t)sz;
    return 1;
  }

  // Read decoded HTTP body bytes into dst.
  // Returns >0 bytes read, 0 on EOF, -1 on stall or framing error.
  int read(uint8_t* dst, size_t maxLen) {
    if (eof || maxLen == 0) return 0;
    if (chunked) {
      if (chunkLeft == 0) {
        int nc = nextChunk();
        if (nc <= 0) return nc;
      }
      size_t want = maxLen < chunkLeft ? maxLen : chunkLeft;
      int rd = readRaw(dst, want);
      if (rd < 0) return -1;
      if (rd == 0) { err = true; eof = true; return -1; }
      chunkLeft -= (size_t)rd;
      wireBytes += (size_t)rd;
      return rd;
    }

    if (contentLen >= 0 && wireBytes >= (size_t)contentLen) {
      eof = true;
      return 0;
    }
    size_t want = maxLen;
    if (contentLen >= 0) {
      size_t left = (size_t)contentLen - wireBytes;
      if (left < want) want = left;
    }
    int rd = readRaw(dst, want);
    if (rd < 0) return -1;
    if (rd == 0) { eof = true; return 0; }
    wireBytes += (size_t)rd;
    if (contentLen >= 0 && wireBytes >= (size_t)contentLen) eof = true;
    return rd;
  }
};

static void logStreamSummary(const ScanCtx& ctx, const char* encoding,
                             size_t compBytes, size_t uncompBytes,
                             uint32_t wallMs, uint32_t scanUs,
                             uint32_t inflateUs, uint32_t readUs,
                             uint32_t nReads) {
  Serial.printf("poll: stream scanned %u bytes, pts=%d trend=%d\n",
                (unsigned)uncompBytes, ctx.snap.pointCount, ctx.snap.trendN);
  if (uncompBytes > 2000000 || ctx.snap.pointCount > 2000)
    Serial.println("poll: WARN payload looks like full history; ?days filter not applied?");
  uint32_t scanMs = scanUs / 1000;
  uint32_t inflateMs = inflateUs / 1000;
  uint32_t readMs = readUs / 1000;
  uint32_t cpuMs = scanMs + inflateMs;
  uint32_t waitMs = wallMs > cpuMs + readMs ? wallMs - cpuMs - readMs : 0;
  uint32_t netMs = wallMs > cpuMs ? wallMs - cpuMs : 0;
  Serial.printf("measure: body encoding=%s comp=%u uncomp=%u wall=%ums scan=%ums inflate=%ums readBytes=%ums wait=%ums reads=%u avgRead=%uB net=%.0fKB/s\n",
                encoding, (unsigned)compBytes, (unsigned)uncompBytes,
                (unsigned)wallMs, (unsigned)scanMs, (unsigned)inflateMs,
                (unsigned)readMs, (unsigned)waitMs, (unsigned)nReads,
                nReads ? (unsigned)(compBytes / nReads) : 0,
                (netMs > 0) ? (double)compBytes / 1.024 / (double)netMs : 0.0);
}

// Stream an uncompressed HTTP body through the scanner. Runs on the background
// poll task into the workspace's private ring + staging snapshot; never touches
// gSnap.
static bool parseStream(ScanCtx& ctx, NetworkClient& stream, int contentLen, bool chunked) {
  uint8_t chunk[512];
  size_t total = 0;
  HttpBodyReader reader(stream, contentLen, chunked);
  // [measure] split wall time into network (wait + readBytes) vs scanner CPU.
  uint32_t tStart = millis();
  uint32_t scanUs = 0;
  while (true) {
    int rd = reader.read(chunk, sizeof(chunk));
    if (rd < 0) {
      if (reader.stalled) {
        Serial.println("poll: stream stall");
        break;
      }
      snprintf(gLastErr, sizeof(gLastErr), "chunk err");
      Serial.println("poll: chunked framing error");
      return false;
    }
    if (rd == 0) break;
    uint32_t s0 = micros();
    for (int k = 0; k < rd; k++) scanFeed(ctx, (char)chunk[k]);
    scanUs += micros() - s0;
    total += (size_t)rd;
  }
  scanFinish(ctx);
  logStreamSummary(ctx, "identity", total, total, millis() - tStart,
                   scanUs, 0, reader.readUs, reader.nReads);
  if (total == 0) {
    snprintf(gLastErr, sizeof(gLastErr), "empty body");
    return false;
  }
  return true;
}

// PSRAM-backed workspace for streaming gzip decompression (~47 KB).
// Allocated on demand in PSRAM so the 8 KB poll-task stack stays light.
static const size_t GZIP_IN_BUF_SIZE = 4096;
struct GzipWork {
  tinfl_decompressor infl;
  uint8_t outDict[TINFL_LZ_DICT_SIZE];
  uint8_t inBuf[GZIP_IN_BUF_SIZE];
};

// Buffered input window shared across RFC 1952 header, tinfl deflate, and
// 8-byte trailer so bytes left over after TINFL_STATUS_DONE feed the trailer.
struct GzipInput {
  HttpBodyReader& reader;
  uint8_t* buf;
  size_t cap;
  size_t pos = 0;
  size_t len = 0;
  bool eof = false;
  // Last 8 body bytes ever received (the RFC 1952 trailer for a single-member
  // stream). ROM tinfl (old miniz) may pull trailer bytes into its bit buffer
  // before returning DONE and does not give them back, so the trailer cannot
  // be re-read from buf; keep a rolling copy instead.
  uint8_t tail[8] = {};
  size_t tailN = 0;

  void noteTail(const uint8_t* p, size_t n) {
    if (n >= sizeof(tail)) {
      memcpy(tail, p + n - sizeof(tail), sizeof(tail));
      tailN = sizeof(tail);
      return;
    }
    size_t keep = tailN + n > sizeof(tail) ? sizeof(tail) - n : tailN;
    memmove(tail, tail + (tailN - keep), keep);
    memcpy(tail + keep, p, n);
    tailN = keep + n;
  }

  // Compact unconsumed bytes and refill from the HTTP body reader.
  // Returns >0 bytes added, 0 on EOF, -1 on stall/framing error.
  int fill() {
    if (pos > 0) {
      size_t rem = len - pos;
      if (rem > 0) memmove(buf, buf + pos, rem);
      pos = 0;
      len = rem;
    }
    if (eof || len >= cap) return 0;
    int n = reader.read(buf + len, cap - len);
    if (n < 0) return -1;
    if (n == 0) { eof = true; return 0; }
    noteTail(buf + len, (size_t)n);
    len += (size_t)n;
    return n;
  }

  bool readByte(uint8_t& out) {
    while (pos >= len) {
      int n = fill();
      if (n <= 0) return false;
    }
    out = buf[pos++];
    return true;
  }

  bool readExact(uint8_t* dst, size_t n) {
    size_t got = 0;
    while (got < n) {
      if (pos >= len) {
        int r = fill();
        if (r <= 0) return false;
      }
      size_t take = len - pos;
      if (take > n - got) take = n - got;
      memcpy(dst + got, buf + pos, take);
      pos += take;
      got += take;
    }
    return true;
  }

  bool skipBytes(size_t n) {
    uint8_t b = 0;
    for (size_t i = 0; i < n; i++) {
      if (!readByte(b)) return false;
    }
    return true;
  }

  bool skipCString() {
    uint8_t b = 0;
    do {
      if (!readByte(b)) return false;
    } while (b != 0);
    return true;
  }
};

// Stream a gzip-compressed HTTP body through ESP32-S3 ROM miniz tinfl into
// scanFeed(). Validates RFC 1952 header and trailing CRC32 + ISIZE.
static bool parseGzipStream(ScanCtx& ctx, NetworkClient& stream, int contentLen, bool chunked) {
  GzipWork* work = (GzipWork*)heap_caps_malloc(sizeof(GzipWork), MALLOC_CAP_SPIRAM);
  if (!work) {
    snprintf(gLastErr, sizeof(gLastErr), "gzip oom");
    Serial.println("gzip: PSRAM alloc fail");
    return false;
  }
  struct WorkGuard {
    GzipWork* ptr;
    ~WorkGuard() { heap_caps_free(ptr); }
  } guard{work};

  HttpBodyReader reader(stream, contentLen, chunked);
  GzipInput in{reader, work->inBuf, GZIP_IN_BUF_SIZE};

  uint32_t tStart = millis();
  uint32_t scanUs = 0;
  uint32_t inflateUs = 0;

  // 1. Parse RFC 1952 gzip header (10-byte fixed header + optional fields).
  uint8_t hdr[10];
  if (!in.readExact(hdr, sizeof(hdr))) {
    snprintf(gLastErr, sizeof(gLastErr), reader.stalled ? "gzip stall" : "gzip hdr");
    Serial.printf("gzip: header read failed (stalled=%d err=%d wire=%u)\n",
                  reader.stalled, reader.err, (unsigned)reader.wireBytes);
    return false;
  }
  if (hdr[0] != 0x1F || hdr[1] != 0x8B || hdr[2] != 0x08 || (hdr[3] & 0xE0) != 0) {
    snprintf(gLastErr, sizeof(gLastErr), "gzip hdr");
    Serial.printf("gzip: bad header %02x %02x cm=%u flg=%02x\n",
                  hdr[0], hdr[1], hdr[2], hdr[3]);
    return false;
  }
  uint8_t flg = hdr[3];
  if (flg & 0x04) {  // FEXTRA
    uint8_t xlenBuf[2];
    if (!in.readExact(xlenBuf, 2)) {
      snprintf(gLastErr, sizeof(gLastErr), "gzip hdr");
      Serial.println("gzip: truncated FEXTRA len");
      return false;
    }
    size_t xlen = (size_t)xlenBuf[0] | ((size_t)xlenBuf[1] << 8);
    if (!in.skipBytes(xlen)) {
      snprintf(gLastErr, sizeof(gLastErr), "gzip hdr");
      Serial.println("gzip: truncated FEXTRA");
      return false;
    }
  }
  if ((flg & 0x08) && !in.skipCString()) {  // FNAME
    snprintf(gLastErr, sizeof(gLastErr), "gzip hdr");
    Serial.println("gzip: truncated FNAME");
    return false;
  }
  if ((flg & 0x10) && !in.skipCString()) {  // FCOMMENT
    snprintf(gLastErr, sizeof(gLastErr), "gzip hdr");
    Serial.println("gzip: truncated FCOMMENT");
    return false;
  }
  if ((flg & 0x02) && !in.skipBytes(2)) {  // FHCRC
    snprintf(gLastErr, sizeof(gLastErr), "gzip hdr");
    Serial.println("gzip: truncated FHCRC");
    return false;
  }

  // 2. Raw deflate decompression via ROM tinfl using a 32 KB wrapping dict.
  tinfl_init(&work->infl);
  size_t outOfs = 0;
  size_t uncompTotal = 0;
  uint32_t crc = MZ_CRC32_INIT;
  bool needInput = (in.pos >= in.len);

  while (true) {
    if (needInput && !in.eof) {
      int r = in.fill();
      if (r < 0) {
        snprintf(gLastErr, sizeof(gLastErr), reader.stalled ? "gzip stall" : "gzip chunk");
        Serial.printf("gzip: read error during inflate (stalled=%d err=%d wire=%u)\n",
                      reader.stalled, reader.err, (unsigned)reader.wireBytes);
        return false;
      }
      needInput = false;
    }

    size_t inBytes = in.len - in.pos;
    size_t outBytes = TINFL_LZ_DICT_SIZE - outOfs;
    // Raw deflate (no TINFL_FLAG_PARSE_ZLIB_HEADER), wrapping 32 KB dictionary
    // (no TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF).
    uint32_t flags = in.eof ? 0u : (uint32_t)TINFL_FLAG_HAS_MORE_INPUT;

    uint32_t d0 = micros();
    tinfl_status st = tinfl_decompress(
        &work->infl,
        work->inBuf + in.pos, &inBytes,
        work->outDict, work->outDict + outOfs, &outBytes,
        flags);
    inflateUs += micros() - d0;

    in.pos += inBytes;
    if (outBytes > 0) {
      const uint8_t* outPtr = work->outDict + outOfs;
      crc = (uint32_t)mz_crc32(crc, outPtr, outBytes);
      uint32_t s0 = micros();
      for (size_t k = 0; k < outBytes; k++) scanFeed(ctx, (char)outPtr[k]);
      scanUs += micros() - s0;
      uncompTotal += outBytes;
      outOfs = (outOfs + outBytes) & (TINFL_LZ_DICT_SIZE - 1);
    }

    if (st == TINFL_STATUS_DONE) break;
    if (st == TINFL_STATUS_HAS_MORE_OUTPUT) continue;
    if (st == TINFL_STATUS_NEEDS_MORE_INPUT) {
      if (in.eof || (in.pos == 0 && in.len == in.cap)) {
        snprintf(gLastErr, sizeof(gLastErr), "gzip trunc");
        Serial.printf("gzip: premature EOF (wire=%u uncomp=%u)\n",
                      (unsigned)reader.wireBytes, (unsigned)uncompTotal);
        return false;
      }
      needInput = true;
      continue;
    }
    snprintf(gLastErr, sizeof(gLastErr), "gzip err %d", (int)st);
    Serial.printf("gzip: tinfl error %d (wire=%u uncomp=%u)\n",
                  (int)st, (unsigned)reader.wireBytes, (unsigned)uncompTotal);
    return false;
  }

  // 3. Verify RFC 1952 8-byte trailer (CRC32 + ISIZE mod 2^32, little-endian).
  // Drain whatever is left of the body (the trailer, minus any bytes tinfl
  // already swallowed), then take the trailer from the rolling tail copy.
  in.pos = in.len;
  while (!in.eof) {
    int r = in.fill();
    if (r < 0) break;
    in.pos = in.len;
  }
  const uint8_t* trailer = in.tail;
  if (!in.eof || in.tailN < 8) {
    snprintf(gLastErr, sizeof(gLastErr), reader.stalled ? "gzip stall" : "gzip trunc");
    Serial.printf("gzip: truncated trailer (stalled=%d wire=%u uncomp=%u)\n",
                  reader.stalled, (unsigned)reader.wireBytes, (unsigned)uncompTotal);
    return false;
  }
  uint32_t expectCrc = (uint32_t)trailer[0]
                     | ((uint32_t)trailer[1] << 8)
                     | ((uint32_t)trailer[2] << 16)
                     | ((uint32_t)trailer[3] << 24);
  uint32_t expectSize = (uint32_t)trailer[4]
                      | ((uint32_t)trailer[5] << 8)
                      | ((uint32_t)trailer[6] << 16)
                      | ((uint32_t)trailer[7] << 24);
  if (expectSize != (uint32_t)uncompTotal) {
    snprintf(gLastErr, sizeof(gLastErr), "gzip isize");
    Serial.printf("gzip: ISIZE mismatch expect=%u got=%u\n",
                  (unsigned)expectSize, (unsigned)(uint32_t)uncompTotal);
    return false;
  }
  if (expectCrc != crc) {
    snprintf(gLastErr, sizeof(gLastErr), "gzip crc");
    Serial.printf("gzip: CRC32 mismatch expect=0x%08x got=0x%08x\n",
                  (unsigned)expectCrc, (unsigned)crc);
    return false;
  }

  scanFinish(ctx);
  logStreamSummary(ctx, "gzip", reader.wireBytes, uncompTotal, millis() - tStart,
                   scanUs, inflateUs, reader.readUs, reader.nReads);
  if (uncompTotal == 0) {
    snprintf(gLastErr, sizeof(gLastErr), "empty body");
    return false;
  }
  return true;
}

// ---- fetch ----
// Contabo /trigger requires Basic Auth; intentionally omit credentials.
// Expected HTTP 401 is logged to Serial only; normal /data polling is unaffected.
static bool triggerUpstreamRefresh() {
  WiFiClientSecure tClient;
  tClient.setInsecure();
  tClient.setTimeout(12);
  HTTPClient thttp;
  thttp.setConnectTimeout(10000);
  thttp.setTimeout(12000);
  if (!thttp.begin(tClient, TRIGGER_URL)) {
    Serial.println("trigger: begin fail");
    return false;
  }
  int code = thttp.POST("");
  String body = thttp.getString();
  thttp.end();
  Serial.printf("trigger: HTTP %d body=%s\n", code, body.c_str());
  return code == 200;
}

// Keep the validator only when it fits. A truncated If-None-Match would never
// match, and a too-long value must not leave the previous tag in place.
static void rememberDataETag(const char* etag) {
  if (!etag || !etag[0]) {
    gDataETag[0] = 0;
    return;
  }
  size_t n = strlen(etag);
  if (n >= sizeof(gDataETag)) {
    gDataETag[0] = 0;
    return;
  }
  memcpy(gDataETag, etag, n + 1);
}

// Runs on the background poll task; gLink/gLastErr are the same shared
// globals the loop thread reads for the bottom bar.
// sendConditional: the 0-point retry passes false so it always downloads a body.
static FetchResult httpFetchParse(ScanCtx& ctx, const char* tag, bool sendConditional) {
  WiFiClientSecure client;
  client.setInsecure();
  client.setTimeout(12);
  HTTPClient http;
  http.setConnectTimeout(15000);
  http.setTimeout(30000);
  // HTTP/1.1 is required so arduino-esp32 HTTPClient emits Accept-Encoding
  // (HTTPClient::addHeader silently drops Accept-Encoding, and useHTTP10(true)
  // omits _acceptEncoding altogether). setReuse(false) keeps Connection: close.
  http.useHTTP10(false);
  http.setReuse(false);
  http.setAcceptEncoding("gzip");
  if (!http.begin(client, DATA_URL)) {
    gLink = LinkState::HttpError;
    snprintf(gLastErr, sizeof(gLastErr), "begin fail");
    Serial.printf("%s: begin fail\n", tag);
    return FetchResult::Fail;
  }
  const char* hdrKeys[] = {"Content-Encoding", "Transfer-Encoding", "ETag"};
  http.collectHeaders(hdrKeys, 3);
  // gPollAllowConditional is gSnap.valid at poll start. No validator, or no
  // published frame, means an unconditional GET (boot must not stick on 304).
  if (sendConditional && gPollAllowConditional && gDataETag[0]) {
    http.addHeader("If-None-Match", gDataETag);
  }
  uint32_t g0 = millis();
  int code = http.GET();
  Serial.printf("measure: %s TLS+GET+headers=%ums\n", tag, (unsigned)(millis() - g0));
  if (code == 304) {
    // No body. Leave ctx.snap and the stored validator alone.
    Serial.println("poll: HTTP 304 not modified");
    http.end();
    return FetchResult::NotModified;
  }
  if (code != 200) {
    // Keep gDataETag: a transport error does not mean the last body changed.
    snprintf(gLastErr, sizeof(gLastErr), "HTTP %d", code);
    gLink = LinkState::HttpError;
    Serial.printf("%s: HTTP %d\n", tag, code);
    http.end();
    return FetchResult::Fail;
  }
  int sz = http.getSize();
  String enc = http.header("Content-Encoding");
  enc.trim();
  enc.toLowerCase();
  bool isGzip = (enc == "gzip" || enc == "x-gzip");
  String te = http.header("Transfer-Encoding");
  te.trim();
  te.toLowerCase();
  bool isChunked = (te.indexOf("chunked") >= 0);
  // Copied off the header String before the stream parse. Over-long values are
  // not stored in etagHdr; the success path clears the saved validator instead.
  char etagHdr[sizeof(gDataETag)];
  size_t etagLen = 0;
  etagHdr[0] = 0;
  {
    String etag = http.header("ETag");
    etagLen = etag.length();
    if (etagLen > 0 && etagLen < sizeof(etagHdr)) {
      memcpy(etagHdr, etag.c_str(), etagLen + 1);
    }
  }
  Serial.printf("%s: HTTP 200 content-length=%d encoding=%s%s\n",
                tag, sz, isGzip ? "gzip" : (enc.length() ? enc.c_str() : "identity"),
                isChunked ? " chunked" : "");
  bool ok = isGzip
      ? parseGzipStream(ctx, http.getStream(), sz, isChunked)
      : parseStream(ctx, http.getStream(), sz, isChunked);
  http.end();
  if (!ok) {
    gDataETag[0] = 0;
    gLink = LinkState::ParseError;
    Serial.printf("%s: parse error (%s)\n", tag, gLastErr);
    return FetchResult::Fail;
  }
  if (ctx.snap.valid && ctx.snap.pointCount > 0) {
    if (etagLen >= sizeof(gDataETag)) {
      // Do not keep a prefix, and do not keep the previous validator either.
      gDataETag[0] = 0;
      Serial.printf("poll: ETag len %u dropped\n", (unsigned)etagLen);
    } else {
      rememberDataETag(etagHdr);
    }
  } else {
    gDataETag[0] = 0;
  }
  return FetchResult::Ok;
}

// Runs on the background poll task. Fills ctx.snap and logs a summary;
// the loop thread publishes ctx.snap into gSnap only on Publish, so a
// failed, empty, or 304 poll keeps the last good screen.
static PollOutcome pollData(ScanCtx& ctx) {
  if (WiFi.status() != WL_CONNECTED) {
    gLink = LinkState::Offline;
    snprintf(gLastErr, sizeof(gLastErr), "wifi down");
    return PollOutcome::Fail;
  }

  FetchResult fetched = httpFetchParse(ctx, "poll", true);
  if (fetched == FetchResult::Fail) return PollOutcome::Fail;
  if (fetched == FetchResult::NotModified) {
    // 304 leaves ctx.snap at the pre-poll reset. Do not treat that as 0 points.
    gLink = LinkState::Online;
    gLastErr[0] = 0;
    return PollOutcome::NotModified;
  }

  if (!ctx.snap.valid || ctx.snap.pointCount <= 0) {
    Serial.println("poll: 0 points, triggering upstream refresh");
    triggerUpstreamRefresh();
    delay(TRIGGER_RETRY_MS);
    scanCtxReset(ctx);
    // Unconditional: the empty 200 already dropped the validator, and a 304
    // here would skip the body this retry exists to obtain.
    FetchResult retry = httpFetchParse(ctx, "poll retry", false);
    if (retry == FetchResult::NotModified) {
      gLink = LinkState::Online;
      gLastErr[0] = 0;
      return PollOutcome::NotModified;
    }
    if (retry == FetchResult::Ok && ctx.snap.valid && ctx.snap.pointCount > 0) {
      gLink = LinkState::Online;
      gLastErr[0] = 0;
      Serial.printf("poll ok (after trigger): pts=%d trend=%d C=%.0f H=%.0f A=%.0f G=%.0f O=%.0f Y=%.0f Gem=%.0f\n",
                    ctx.snap.pointCount, ctx.snap.trendN,
                    ctx.snap.src[0].remainWeek, ctx.snap.src[1].remainWeek,
                    ctx.snap.src[2].remainWeek, ctx.snap.src[3].remainWeek,
                    ctx.snap.src[4].remainWeek, ctx.snap.src[5].remainWeek, ctx.snap.src[6].remainWeek);
      return PollOutcome::Publish;
    }
    gLink = LinkState::Empty;
    snprintf(gLastErr, sizeof(gLastErr), "0 points");
    return PollOutcome::Fail;
  }

  gLink = LinkState::Online;
  gLastErr[0] = 0;
  Serial.printf("poll ok: pts=%d trend=%d C=%.0f H=%.0f A=%.0f G=%.0f O=%.0f Y=%.0f Gem=%.0f\n",
                ctx.snap.pointCount, ctx.snap.trendN,
                ctx.snap.src[0].remainWeek, ctx.snap.src[1].remainWeek,
                ctx.snap.src[2].remainWeek, ctx.snap.src[3].remainWeek,
                ctx.snap.src[4].remainWeek, ctx.snap.src[5].remainWeek, ctx.snap.src[6].remainWeek);
  return PollOutcome::Publish;
}

// ---- drawing primitives ----
static void drawStatusContent(const char* title, const char* line2, const char* line3) {
  u8g2.clearBuffer();
  u8g2.setDrawColor(1);
  u8g2.setFont(u8g2_font_helvB12_tf);
  strCenter(W / 2, H / 2 - 20, title);
  u8g2.setFont(u8g2_font_6x13_tf);
  if (line2) strCenter(W / 2, H / 2 + 6, line2);
  if (line3) strCenter(W / 2, H / 2 + 26, line3);
}

static void drawStatusScreen(const char* title, const char* line2, const char* line3) {
  drawStatusContent(title, line2, line3);
  u8g2.sendBuffer();
}

static void drawBottomBar(const char* extraHint) {
  u8g2.drawHLine(8, 258, W - 16);
  u8g2.setFont(u8g2_font_6x13_tf);
  const char* sl = linkLabel(gLink);
  u8g2.drawStr(10, 278, sl);
  int sx = 10 + u8g2.getStrWidth(sl) + 6;
  if (gLink == LinkState::Online) u8g2.drawDisc(sx + 3, 273, 3);
  else u8g2.drawCircle(sx + 3, 273, 3);

  char mid[40];
  if (extraHint && extraHint[0]) snprintf(mid, sizeof(mid), "%s", extraHint);
  else if (gLink == LinkState::Online && gSnap.ingestShort[0])
    snprintf(mid, sizeof(mid), "ingest %s", gSnap.ingestShort);
  else if (gLastErr[0]) snprintf(mid, sizeof(mid), "%.*s", (int)sizeof(mid) - 1, gLastErr);
  else snprintf(mid, sizeof(mid), "auto 1m");

  // Same size as "live" for readability (was 5x8 — too small on RLCD)
  u8g2.setFont(u8g2_font_6x13_tf);
  u8g2.drawStr(sx + 14, 278, mid);

  char pg[8];
  snprintf(pg, sizeof(pg), "P%d", gPage);
  int batReserve = (gBat >= 0) ? 70 : 24;
  strRight(W - batReserve, 278, pg);

  drawBatteryRight(W - 12, 267, gBat);
}

// ---- pages ----
// line styles: 0 solid, 1 thick dotted, 2 thick dash-dot, 3 double solid,
// 4 thin dashed (single-pixel dashes)
static void plotSegment(int x0, int y0, int x1, int y1, int style) {
  if (style == 0 || style == 6) {
    u8g2.drawLine(x0, y0, x1, y1);
  } else if (style == 1) {
    // thick dotted: 2x2 blobs every few steps
    int dx = x1 - x0, dy = y1 - y0;
    int steps = max(abs(dx), abs(dy));
    if (steps <= 0) {
      u8g2.drawBox(x0, y0, 2, 2);
      return;
    }
    for (int i = 0; i <= steps; i += 4) {
      int x = x0 + (int)((long)dx * i / steps);
      int y = y0 + (int)((long)dy * i / steps);
      u8g2.drawBox(x, y - 1, 2, 3);  // thicker than 1px dots
    }
  } else if (style == 2) {
    // thick dash-dot: short solid runs, double thickness
    int dx = x1 - x0, dy = y1 - y0;
    int steps = max(abs(dx), abs(dy));
    if (steps <= 0) {
      u8g2.drawBox(x0, y0 - 1, 2, 3);
      return;
    }
    for (int i = 0; i <= steps; i++) {
      if ((i % 10) < 6) {
        int x = x0 + (int)((long)dx * i / steps);
        int y = y0 + (int)((long)dy * i / steps);
        u8g2.drawPixel(x, y);
        u8g2.drawPixel(x, y - 1);
        u8g2.drawPixel(x, y + 1);
      }
    }
  } else if (style == 4) {
    // thin dashed: single-pixel dashes with gaps
    int dx = x1 - x0, dy = y1 - y0;
    int steps = max(abs(dx), abs(dy));
    if (steps <= 0) {
      u8g2.drawPixel(x0, y0);
      return;
    }
    for (int i = 0; i <= steps; i++) {
      if ((i % 8) < 4) {
        int x = x0 + (int)((long)dx * i / steps);
        int y = y0 + (int)((long)dy * i / steps);
        u8g2.drawPixel(x, y);
      }
    }
  } else if (style == 5) {
    // thin dotted: single pixel every 3 steps
    int dx = x1 - x0, dy = y1 - y0;
    int steps = max(abs(dx), abs(dy));
    if (steps <= 0) {
      u8g2.drawPixel(x0, y0);
      return;
    }
    for (int i = 0; i <= steps; i += 3) {
      u8g2.drawPixel(x0 + (int)((long)dx * i / steps), y0 + (int)((long)dy * i / steps));
    }
  } else {
    // thick solid (double line)
    u8g2.drawLine(x0, y0, x1, y1);
    u8g2.drawLine(x0, y0 - 1, x1, y1 - 1);
  }
}

static void drawTrendSeries(int left, int top, int cw, int ch, int srcIdx, int style) {
  int n = gSnap.trendN;
  if (n < 2) return;

  // stream segment by segment; TREND_N-sized coordinate buffers would be too
  // much stack now that the window holds hundreds of points
  int px = 0, py = 0;
  bool pen = false;
  for (int i = 0; i < n; i++) {
    int8_t v = gSnap.trend[srcIdx][i];
    if (v < 0) {
      pen = false;
      continue;
    }
    int x = left + (int)((long)i * (cw - 1) / (n - 1));
    int y = top + ch - 1 - (int)((long)v * (ch - 1) / 100);
    if (pen) plotSegment(px, py, x, y, style);
    if (style == 6 && (!pen || i % 24 == 0)) u8g2.drawCircle(x, y, 2);
    px = x;
    py = y;
    pen = true;
  }
}

static void renderTrend() {
  u8g2.clearBuffer();
  u8g2.setDrawColor(1);
  gBat = readBatteryPct();

  u8g2.setFont(u8g2_font_helvB12_tf);
  u8g2.drawStr(10, 18, "WEEK REMAIN TREND");
  u8g2.setFont(u8g2_font_6x13_tf);
  char hdr[20];
  snprintf(hdr, sizeof(hdr), "LAST %d PTS", gSnap.trendN > 0 ? gSnap.trendN : TREND_N);
  strRight(W - 12, 16, hdr);
  u8g2.drawHLine(8, 24, W - 16);
  u8g2.drawHLine(8, 25, W - 16);

  // Draw the same styles beside their names, in the dashboard order.
  const int styles[N_SOURCES] = {0, 1, 4, 2, 3, 5, 6};
  u8g2.setFont(u8g2_font_6x10_tf);
  for (int col = 0; col < N_SOURCES; col++) {
    const int idx = DISPLAY_ORDER[col];
    const int x = 10 + (col % 4) * 96;
    const int y = 39 + (col / 4) * 14;
    plotSegment(x, y - 3, x + 18, y - 3, styles[idx]);
    if (styles[idx] == 6) u8g2.drawCircle(x + 9, y - 3, 2);
    u8g2.drawStr(x + 24, y, gSnap.src[idx].name);
  }

  const int left = 40, top = 60, cw = 346, ch = 178;
  u8g2.drawFrame(left, top, cw, ch);

  // y labels + daily guides (100/7)
  u8g2.setFont(u8g2_font_6x13_tf);
  u8g2.drawStr(4, top + 10, "100");
  u8g2.drawStr(10, top + ch / 2 + 4, "50");
  u8g2.drawStr(16, top + ch - 2, "0");
  for (int i = 1; i <= 6; i++) {
    int y = top + ch - 1 - (int)((long)(100.0f / 7.0f * i) * (ch - 1) / 100);
    for (int x = left + 2; x < left + cw - 2; x += 6)
      u8g2.drawPixel(x, y);
  }

  if (gSnap.trendN >= 2) {
    for (int idx = 0; idx < N_SOURCES; idx++)
      drawTrendSeries(left, top, cw, ch, idx, styles[idx]);
  } else {
    u8g2.setFont(u8g2_font_6x13_tf);
    strCenter(left + cw / 2, top + ch / 2, "not enough points");
  }

  u8g2.setFont(u8g2_font_6x13_tf);
  if (gSnap.trendStartLbl[0]) u8g2.drawStr(left, top + ch + 14, gSnap.trendStartLbl);
  if (gSnap.trendEndLbl[0]) strRight(left + cw, top + ch + 14, gSnap.trendEndLbl);

  drawBottomBar(nullptr);  // show ingest / status (same size as live)
}

// ---- per-source 10d chart pages (P2-P5) ----
static int firstTrendValid(int srcIdx) {
  for (int i = 0; i < gSnap.trendN; i++) {
    if (gSnap.trend[srcIdx][i] >= 0 && gSnap.trendTs[i] > 100000) return i;
  }
  return -1;
}

static int lastTrendValid(int srcIdx) {
  for (int i = gSnap.trendN - 1; i >= 0; i--) {
    if (gSnap.trend[srcIdx][i] >= 0 && gSnap.trendTs[i] > 100000) return i;
  }
  return -1;
}

static long clampEpoch(long value, long lo, long hi) {
  if (value < lo) return lo;
  if (value > hi) return hi;
  return value;
}

static int trendChartX(long ts, int left, int cw, long start, long end) {
  long span = end - start;
  if (span <= 0) return left;
  long long offset = (long long)(ts - start) * (cw - 1);
  return left + (int)(offset / span);
}

static int trendChartY(int remain, int top, int ch) {
  if (remain < 0) remain = 0;
  if (remain > 100) remain = 100;
  return top + ch - 1 - (int)((long)remain * (ch - 1) / 100L);
}

static void fmtChartMd(long epoch, char* out, size_t n) {
  if (epoch <= 100000) {
    snprintf(out, n, "--");
    return;
  }
  time_t t = (time_t)epoch;
  struct tm tm;
  localtime_r(&t, &tm);
  strftime(out, n, "%m/%d", &tm);
}

static int collectTrendResetEvents(int srcIdx) {
  gTrendEventN = 0;
  int previous = -1;
  for (int i = 0; i < gSnap.trendN; i++) {
    int currentRemain = gSnap.trend[srcIdx][i];
    if (currentRemain < 0 || gSnap.trendTs[i] <= 100000) continue;

    if (previous >= 0 && gTrendEventN < TREND_EVENT_MAX) {
      int previousRemain = gSnap.trend[srcIdx][previous];
      long previousTs = gSnap.trendTs[previous];
      long currentTs = gSnap.trendTs[i];
      long previousDue = gSnap.trendResetWeek[srcIdx][previous];
      long currentDue = gSnap.trendResetWeek[srcIdx][i];
      int jump = currentRemain - previousRemain;
      bool scheduleRolled = previousDue > 100000 && currentDue > 100000
                            && currentDue - previousDue > 45L * 60L;
      bool expectedInWindow = previousDue > 100000
                              && previousDue >= previousTs - 20L * 60L
                              && previousDue <= currentTs + 20L * 60L;

      if (jump >= 5 || (scheduleRolled && expectedInWindow)) {
        TrendResetEvent& event = gTrendEvents[gTrendEventN++];
        event.time = expectedInWindow ? clampEpoch(previousDue, previousTs, currentTs) : currentTs;
        event.due = currentDue;
        event.beforeRemain = previousRemain;
        event.afterRemain = currentRemain;
        event.confirmed = expectedInWindow || (scheduleRolled && jump >= 20);
      }
    }
    previous = i;
  }

  // Collapse duplicate markers caused by a simple/history-only pair around one reset.
  int write = 0;
  for (int i = 0; i < gTrendEventN; i++) {
    if (write > 0 && gTrendEvents[i].time - gTrendEvents[write - 1].time < 10L * 60L) {
      if (gTrendEvents[i].confirmed) gTrendEvents[write - 1] = gTrendEvents[i];
      continue;
    }
    if (write != i) gTrendEvents[write] = gTrendEvents[i];
    write++;
  }
  gTrendEventN = write;
  return gTrendEventN;
}

static float trendUsedSlope(int srcIdx, int firstIdx, int lastIdx, long cycleStart) {
  int count = 0;
  float sumX = 0.0f;
  float sumY = 0.0f;
  for (int i = firstIdx; i <= lastIdx; i++) {
    if (gSnap.trend[srcIdx][i] < 0 || gSnap.trendTs[i] < cycleStart) continue;
    float x = (float)(gSnap.trendTs[i] - cycleStart) / 86400.0f;
    float y = 100.0f - (float)gSnap.trend[srcIdx][i];
    sumX += x;
    sumY += y;
    count++;
  }
  if (count < 3) return -1.0f;

  float meanX = sumX / count;
  float meanY = sumY / count;
  float numerator = 0.0f;
  float denominator = 0.0f;
  for (int i = firstIdx; i <= lastIdx; i++) {
    if (gSnap.trend[srcIdx][i] < 0 || gSnap.trendTs[i] < cycleStart) continue;
    float x = (float)(gSnap.trendTs[i] - cycleStart) / 86400.0f;
    float y = 100.0f - (float)gSnap.trend[srcIdx][i];
    numerator += (x - meanX) * (y - meanY);
    denominator += (x - meanX) * (x - meanX);
  }
  return denominator > 0.0f ? numerator / denominator : -1.0f;
}

static void drawTrendIdeal(int srcIdx, int left, int top, int cw, int ch,
                           long domainStart, long domainEnd) {
  int first = firstTrendValid(srcIdx);
  if (first < 0) return;

  if (gTrendEventN <= 0) {
    long due = gSnap.src[srcIdx].resetWeek;
    if (due > gSnap.trendTs[first]) {
      long t0 = max(domainStart, gSnap.trendTs[first]);
      long t1 = min(domainEnd, due);
      long span = due - gSnap.trendTs[first];
      int startUsed = 100 - gSnap.trend[srcIdx][first];
      int remain0 = 100 - startUsed;
      int remain1 = span > 0 ? 100 - (int)((long long)100 * (t1 - gSnap.trendTs[first]) / span) : 0;
      if (t1 > t0) plotSegment(trendChartX(t0, left, cw, domainStart, domainEnd),
                               trendChartY(remain0, top, ch),
                               trendChartX(t1, left, cw, domainStart, domainEnd),
                               trendChartY(remain1, top, ch), 1);
    }
    return;
  }

  for (int i = 0; i < gTrendEventN; i++) {
    const TrendResetEvent& event = gTrendEvents[i];
    long due = event.due > event.time ? event.due : gSnap.src[srcIdx].resetWeek;
    long nextEvent = (i + 1 < gTrendEventN) ? gTrendEvents[i + 1].time : due;
    long segmentEnd = due > 100000 ? min(due, nextEvent) : nextEvent;
    if (segmentEnd <= event.time) continue;

    long t0 = max(domainStart, event.time);
    long t1 = min(domainEnd, segmentEnd);
    if (t1 <= t0) continue;

    int remain0 = due > event.time
                    ? 100 - (int)((long long)100 * (t0 - event.time) / (due - event.time))
                    : 100;
    int remain1 = due > event.time
                    ? 100 - (int)((long long)100 * (t1 - event.time) / (due - event.time))
                    : 0;
    if (remain0 < 0) remain0 = 0;
    if (remain0 > 100) remain0 = 100;
    if (remain1 < 0) remain1 = 0;
    if (remain1 > 100) remain1 = 100;
    plotSegment(trendChartX(t0, left, cw, domainStart, domainEnd),
                trendChartY(remain0, top, ch),
                trendChartX(t1, left, cw, domainStart, domainEnd),
                trendChartY(remain1, top, ch), 1);
  }
}

static void renderSourceTrend(int srcIdx) {
  u8g2.clearBuffer();
  u8g2.setDrawColor(1);
  gBat = readBatteryPct();

  int first = firstTrendValid(srcIdx);
  int last = lastTrendValid(srcIdx);
  if (!gSnap.src[srcIdx].ok || first < 0 || last < 0) {
    drawStatusContent(gSnap.src[srcIdx].name, "NO WEEK DATA", "poll again");
    return;
  }

  collectTrendResetEvents(srcIdx);
  long dataStart = gSnap.trendTs[first];
  long dataEnd = gSnap.trendTs[last];
  long nextDue = gSnap.src[srcIdx].resetWeek;
  long domainEnd = nextDue > dataEnd ? nextDue : dataEnd;
  if (domainEnd <= dataStart) domainEnd = dataStart + 86400L;

  int latestEvent = -1;
  for (int i = 0; i < gTrendEventN; i++) {
    if (gTrendEvents[i].time <= dataEnd) latestEvent = i;
  }

  long cycleStart = latestEvent >= 0 ? gTrendEvents[latestEvent].time : dataStart;
  long cycleDue = latestEvent >= 0 && gTrendEvents[latestEvent].due > cycleStart
                    ? gTrendEvents[latestEvent].due : nextDue;
  int cycleFirst = first;
  while (cycleFirst <= last && gSnap.trendTs[cycleFirst] < cycleStart) cycleFirst++;

  float target = -1.0f;
  if (cycleDue > cycleStart) {
    int startUsed = latestEvent >= 0 ? 0 : 100 - gSnap.trend[srcIdx][first];
    float days = (float)(cycleDue - cycleStart) / 86400.0f;
    if (days > 0.0f) target = (100.0f - startUsed) / days;
  }

  float actual = -1.0f;
  if (cycleFirst <= last && dataEnd - cycleStart >= MIN_SLOPE_WINDOW_SEC)
    actual = trendUsedSlope(srcIdx, cycleFirst, last, cycleStart);

  const char* pace = "--";
  if (actual >= 0.0f && target > 0.0f) {
    if (actual > target * (1.0f + SLOPE_TOLERANCE_SEVERE)) pace = "VERY FAST";
    else if (actual > target * (1.0f + SLOPE_TOLERANCE)) pace = "FAST";
    else if (actual < target * (1.0f - SLOPE_TOLERANCE_SEVERE)) pace = "VERY SLOW";
    else if (actual < target * (1.0f - SLOPE_TOLERANCE)) pace = "SLOW";
    else pace = "ON PACE";
  } else if (latestEvent >= 0 && dataEnd - cycleStart < MIN_SLOPE_WINDOW_SEC) {
    pace = "RESET";
  }

  char title[24], meta[32], slopeLine[40], actualStr[8], targetStr[8];
  snprintf(title, sizeof(title), "%s REMAIN", gSnap.src[srcIdx].name);
  snprintf(meta, sizeof(meta), "P%d  LAST 10D", gPage);
  if (actual >= 0.0f) snprintf(actualStr, sizeof(actualStr), "%.1f", actual);
  else snprintf(actualStr, sizeof(actualStr), "--");
  if (target >= 0.0f) snprintf(targetStr, sizeof(targetStr), "%.1f", target);
  else snprintf(targetStr, sizeof(targetStr), "--");
  snprintf(slopeLine, sizeof(slopeLine), "R %.0f%%  S %s  T %s/d",
           gSnap.trend[srcIdx][last] * 1.0f, actualStr, targetStr);

  u8g2.setFont(u8g2_font_helvB12_tf);
  u8g2.drawStr(10, 18, title);
  u8g2.setFont(u8g2_font_6x13_tf);
  strRight(W - 12, 16, meta);
  u8g2.drawStr(10, 38, slopeLine);
  strRight(W - 12, 38, pace);
  char daily[20] = "DAY --";
  float budget = dailyBudgetPct(gSnap.src[srcIdx]);
  if (budget >= 0) snprintf(daily, sizeof(daily), "DAY %.0f%%", budget);
  char forecast[32];
  usage_forecast::formatForecast(forecast, sizeof(forecast),
                                 combinedForecast(srcIdx, (long)time(nullptr)));
  u8g2.drawStr(10, 54, daily);
  strRight(W - 12, 54, forecast);
  u8g2.drawHLine(8, 59, W - 16);

  const int left = 40, top = 65, cw = 346, ch = 173;
  u8g2.drawFrame(left, top, cw, ch);
  u8g2.setFont(u8g2_font_6x13_tf);
  u8g2.drawStr(4, top + 10, "100");
  u8g2.drawStr(10, top + ch / 2 + 4, "50");
  u8g2.drawStr(16, top + ch - 2, "0");
  for (int i = 1; i <= 3; i++) {
    int y = top + ch - 1 - (int)((long)(25 * i) * (ch - 1) / 100L);
    for (int x = left + 2; x < left + cw - 2; x += 6) u8g2.drawPixel(x, y);
  }

  drawTrendIdeal(srcIdx, left, top, cw, ch, dataStart, domainEnd);

  for (int i = 0; i < gTrendEventN; i++) {
    const TrendResetEvent& event = gTrendEvents[i];
    if (event.time < dataStart || event.time > domainEnd) continue;
    int x = trendChartX(event.time, left, cw, dataStart, domainEnd);
    for (int y = top + 2; y < top + ch - 2; y += 6) u8g2.drawVLine(x, y, 3);
    u8g2.drawCircle(x, trendChartY(event.afterRemain, top, ch), 2);
    u8g2.drawStr(x + 3, top + 12, event.confirmed ? "R" : "?");
  }

  if (nextDue > dataEnd && nextDue <= domainEnd) {
    int x = trendChartX(nextDue, left, cw, dataStart, domainEnd);
    for (int y = top + 2; y < top + ch - 2; y += 6) u8g2.drawVLine(x, y, 3);
    u8g2.drawStr(x - 18, top + 26, "DUE");
  }

  int previous = -1;
  for (int i = first; i <= last; i++) {
    if (gSnap.trend[srcIdx][i] < 0 || gSnap.trendTs[i] <= 100000) {
      previous = -1;
      continue;
    }
    int x = trendChartX(gSnap.trendTs[i], left, cw, dataStart, domainEnd);
    int y = trendChartY(gSnap.trend[srcIdx][i], top, ch);
    if (previous >= 0) {
      int px = trendChartX(gSnap.trendTs[previous], left, cw, dataStart, domainEnd);
      int py = trendChartY(gSnap.trend[srcIdx][previous], top, ch);
      u8g2.drawLine(px, py, x, y);
    }
    u8g2.drawPixel(x, y);
    previous = i;
  }

  char startLbl[8], endLbl[8];
  fmtChartMd(dataStart, startLbl, sizeof(startLbl));
  fmtChartMd(domainEnd, endLbl, sizeof(endLbl));
  u8g2.drawStr(left, top + ch + 14, startLbl);
  strRight(left + cw, top + ch + 14, endLbl);
  drawBottomBar("R=reset D=due");
}

// Missing values in the published snapshot use -1 for balance and 0 for reset.
static void drawQuotaWindow(int y, int balanceRight, int resetRight, float remaining, long reset) {
  char text[16] = "--";
  if (remaining >= 0) snprintf(text, sizeof(text), "%.0f%%", remaining);
  u8g2.setFont(u8g2_font_helvB12_tf);
  strRight(balanceRight, y, text);
  fmtReset(reset, text, sizeof(text));
  u8g2.setFont(u8g2_font_helvR10_tf);
  strRight(resetRight, y, text);
}

// R1, 400x300, 1bpp. Seven rows end above the shared footer at y=258.
static void renderCombined() {
  u8g2.clearBuffer();
  gBat = readBatteryPct();

  u8g2.setDrawColor(1);
  u8g2.setFont(u8g2_font_helvB12_tf);
  u8g2.drawStr(8, 20, "QUOTA OVERVIEW");
  char stamp[16] = "--/-- --:--";
  struct tm clock;
  if (haveLocalTime(&clock)) strftime(stamp, sizeof(stamp), "%m/%d %H:%M", &clock);
  u8g2.setFont(u8g2_font_helvB10_tf);
  strRight((gShowUpdateBadge || gPollBusy) ? W - 38 : W - 8, 19, stamp);

  u8g2.drawBox(8, 30, 384, 20);
  u8g2.setDrawColor(0);
  u8g2.setFont(u8g2_font_helvB10_tf);
  strCenter(135, 45, "WEEKLY");
  strCenter(255, 45, "5 HOURS");
  strCenter(355, 45, "PACE");
  u8g2.setDrawColor(1);
  u8g2.setFont(u8g2_font_6x13_tf);
  u8g2.drawStr(10, 65, "SOURCE");
  strRight(122, 65, "LEFT");
  strRight(185, 65, "RESET IN");
  strRight(242, 65, "LEFT");
  strRight(306, 65, "RESET IN");
  strCenter(355, 65, "WEEKLY");
  u8g2.drawHLine(8, 69, 384);

  for (int row = 0; row < N_SOURCES; row++) {
    const SourceUi& src = gSnap.src[DISPLAY_ORDER[row]];
    int baseline = 90 + 27 * row;
    u8g2.setFont(u8g2_font_helvB10_tf);
    u8g2.drawStr(10, baseline, src.name);
    drawQuotaWindow(baseline, 122, 185, src.remainWeek, src.resetWeek);
    drawQuotaWindow(baseline, 242, 306, src.remain5h, src.reset5h);
    u8g2.setFont(u8g2_font_helvB08_tf);
    strCenter(355, baseline, combinedPace(src));
  }
  u8g2.drawVLine(76, 52, 205);
  u8g2.drawVLine(192, 52, 205);
  u8g2.drawVLine(313, 52, 205);
  drawBottomBar(nullptr);
}

static void render() {
  if ((gLink == LinkState::WifiSetup || gLink == LinkState::Connecting || gLink == LinkState::Booting)
      && !gSnap.valid) {
    drawStatusContent(
      gLink == LinkState::WifiSetup ? "WIFI SETUP" :
      gLink == LinkState::Connecting ? "CONNECTING" : "BOOTING",
      gLink == LinkState::WifiSetup ? "AP: AIUsage-RLCD" : "aiusage-web",
      gLink == LinkState::WifiSetup ? "open 192.168.4.1" : DATA_URL);
  } else {
    int view = PAGE_VIEW[gPage % PAGE_COUNT];
    if (view == VIEW_COMBINED) renderCombined();
    else if (view == VIEW_TREND) renderTrend();
    else if (view >= 0 && view < N_SOURCES) renderSourceTrend(view);
    else renderCombined();
  }

  // Badges drawn after page render so they overlay regardless of page:
  // SYNC while a background poll is fetching; UPD for 1s after new data lands.
  if (gPollBusy) {
    u8g2.setDrawColor(1);
    u8g2.drawBox(W - 34, 0, 34, 12);
    u8g2.setDrawColor(0);
    u8g2.setFont(u8g2_font_6x13_tf);
    u8g2.drawStr(W - 32, 10, "SYNC");
    u8g2.setDrawColor(1);
  }
  drawUpdateBadge();
  u8g2.sendBuffer();
}

// Small "UPD" badge in top-right corner to signal fresh data was fetched.
// Drawn after page render so it overlays regardless of current page.
static void drawUpdateBadge() {
  if (!gShowUpdateBadge) return;
  // Inverted box: black background, white text
  u8g2.setDrawColor(1);
  u8g2.drawBox(W - 28, 0, 28, 12);
  u8g2.setDrawColor(0);
  u8g2.setFont(u8g2_font_6x13_tf);
  u8g2.drawStr(W - 26, 10, "UPD");
  u8g2.setDrawColor(1);
}

// ---- WiFi (connect only for poll / portal; radio OFF between) ----
static bool secretsConfigured() {
  if (!WIFI_SSID[0]) return false;
  if (strcmp(WIFI_SSID, "YOUR_WIFI_SSID") == 0) return false;
  return true;
}

static void radioOff() {
  if (WiFi.getMode() == WIFI_OFF) return;
  WiFi.disconnect(true);
  delay(30);
  WiFi.mode(WIFI_OFF);
  Serial.println("WiFi radio off");
}

static bool ensureWifi(uint32_t timeoutMs) {
  if (WiFi.status() == WL_CONNECTED) return true;

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(true);

  if (secretsConfigured()) {
    Serial.printf("WiFi begin SSID=%s\n", WIFI_SSID);
    WiFi.begin(WIFI_SSID, WIFI_PASS);
  } else {
    // NVS credentials from prior WiFiManager session
    Serial.println("WiFi begin (saved creds)");
    WiFi.begin();
  }

  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - start) < timeoutMs) {
    delay(200);
  }
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("WiFi OK %s\n", WiFi.localIP().toString().c_str());
    Serial.printf("measure: wifi connect=%ums rssi=%d\n", (unsigned)(millis() - start), WiFi.RSSI());
    return true;
  }
  Serial.println("WiFi connect fail");
  return false;
}

// ---- background poll (FreeRTOS task) ----
// The /data fetch (Wi-Fi connect + 5.5 MB stream scan) used to run inline in
// loop(), blocking button handling for 6-10s per poll: short presses during a
// poll were silently lost, which looked like a freeze. The poll now runs in a
// short-lived FreeRTOS task; loop() keeps scanning BOOT every 50 ms, so page
// flips work even mid-poll. The scanner accumulates into ctx.snap; on success
// the loop thread swaps it into gSnap under gPollMutex, so render() never
// sees a half-written snapshot.
static ScanCtx* gPollCtx = nullptr;              // PSRAM workspace, single-owner

static portMUX_TYPE gPollMux = portMUX_INITIALIZER_UNLOCKED;  // cross-core flag handoff

static void pollTaskFn(void* arg) {
  ScanCtx& ctx = *gPollCtx;
  PollOutcome outcome = PollOutcome::Fail;
  uint32_t p0 = millis();  // [measure]
  if (ensureWifi(WIFI_CONNECT_MS)) {
    // NOTE: WiFi.setSleep(false) here was tried 2026-11-27 and did not help
    // (78-88 KB/s vs 51-91 KB/s with modem sleep). The cap is lwIP's TCP
    // receive window (CONFIG_LWIP_TCP_WND_DEFAULT=5760 in the precompiled
    // arduino-esp32 3.3.7 libs): ~5.7 KB per RTT. Shrinking bytes (gzip) is
    // the lever, not radio power mode.
    outcome = pollData(ctx);
  } else {
    if (!gSnap.valid) {
      gLink = LinkState::Offline;
      snprintf(gLastErr, sizeof(gLastErr), "wifi down");
    } else {
      // Keep showing last snapshot; Online→idle in linkLabel when radio off.
      snprintf(gLastErr, sizeof(gLastErr), "wifi fail");
    }
  }
  // 304 counts as ok: the link succeeded and the screen stays as published.
  bool ok = (outcome != PollOutcome::Fail);
  Serial.printf("measure: poll total=%ums ok=%d\n", (unsigned)(millis() - p0), ok);
  radioOff();  // radio only for poll; time keeps running locally
  portENTER_CRITICAL(&gPollMux);
  gPollResultOk = (outcome == PollOutcome::Publish);
  gPollResultNotModified = (outcome == PollOutcome::NotModified);
  gPollResultReady = true;
  portEXIT_CRITICAL(&gPollMux);
  vTaskDelete(nullptr);
}

// Kick off a background poll. Returns false if one is already running.
// showUpd: publish-time 1s "UPD" badge (manual-flip deferred poll).
static bool startPollAsync(bool showUpd) {
  if (gPollBusy) return false;
  if (!gPollCtx) {
    gPollCtx = (ScanCtx*)ps_malloc(sizeof(ScanCtx));
    if (!gPollCtx) {
      Serial.println("poll: ps_malloc fail");
      return false;
    }
  }
  scanCtxReset(*gPollCtx);
  // Captured on the loop thread. gSnap is not read by the poll task for the
  // conditional request (the wifi-fail path still peeks gSnap.valid).
  bool allowConditional = gSnap.valid;
  portENTER_CRITICAL(&gPollMux);
  gPollResultReady = false;
  gPollResultOk = false;
  gPollResultNotModified = false;
  gPollAllowConditional = allowConditional;
  portEXIT_CRITICAL(&gPollMux);
  gPollResultShowUpd = showUpd;
  gPollBusy = true;
  BaseType_t rc = xTaskCreate(pollTaskFn, "poll", 8192, nullptr, 1, nullptr);
  if (rc != pdPASS) {
    Serial.println("poll: xTaskCreate fail");
    gPollBusy = false;
    return false;
  }
  return true;
}

// Loop-side: publish a finished poll result, if any. The render/UPD badge
// side effects are left to the caller (loop) so they batch into one frame.
static bool servicePollResult(uint32_t now) {
  bool ready;
  portENTER_CRITICAL(&gPollMux);
  ready = gPollResultReady;
  if (ready) gPollResultReady = false;
  portEXIT_CRITICAL(&gPollMux);
  if (!ready) return false;
  gPollBusy = false;  // poll task has exited; workspace is single-owner again
  // Copied onto the loop thread. gPollResultNotModified stays set until the
  // next startPollAsync, so the portal check must use this one-shot copy.
  gPollConsumedNotModified = gPollResultNotModified;

  bool published = false;
  bool showUpd = gPollResultShowUpd;
  gPollResultShowUpd = false;
  if (gPollResultNotModified) {
    // 304: gSnap already matches the server. No swap, forecast log, or UPD.
    published = false;
  } else if (gPollResultOk && gPollCtx) {
    if (xSemaphoreTake(gPollMutex, portMAX_DELAY) == pdTRUE) {
      gSnap = gPollCtx->snap;
      xSemaphoreGive(gPollMutex);
    }
    logCombinedForecasts();
    published = true;
  }
  if (showUpd && published) {
    gShowUpdateBadge = true;
    gUpdateBadgeUntil = now + UPD_BADGE_MS;
  }
  return published;
}

static void startWifiPortal() {
  gLink = LinkState::WifiSetup;
  drawStatusScreen("WIFI SETUP", "AP: AIUsage-RLCD", "open 192.168.4.1");
  WiFi.mode(WIFI_STA);  // portal needs radio on
  WiFiManager wm;
  wm.setConfigPortalTimeout(300);
  bool ok = wm.startConfigPortal("AIUsage-RLCD");
  if (!ok) {
    if (WiFi.status() != WL_CONNECTED) {
      if (!gSnap.valid) gLink = LinkState::Offline;
      snprintf(gLastErr, sizeof(gLastErr), "portal timeout");
    } else {
      configTime(8 * 3600, 0, "pool.ntp.org", "time.nist.gov", "ntp.aliyun.com");
    }
  } else {
    Serial.printf("WiFi OK %s\n", WiFi.localIP().toString().c_str());
    configTime(8 * 3600, 0, "pool.ntp.org", "time.nist.gov", "ntp.aliyun.com");
  }
  radioOff();
  render();
  noteDrawnMinute();
  // Portal blocked loop() (WiFiManager is synchronous); kick a background
  // refresh so the dashboard comes back with fresh data + shows SYNC/UPD.
  if (WiFi.status() == WL_CONNECTED) startPollAsync(false);
}

static void connectWiFi() {
  gLink = LinkState::Connecting;
  render();

  if (secretsConfigured()) {
    if (ensureWifi(WIFI_CONNECT_MS)) return;
    Serial.println("WiFi secrets failed, opening portal");
  }

  // Prefer saved credentials via autoConnect (NVS from previous portal)
  gLink = LinkState::WifiSetup;
  render();
  WiFi.mode(WIFI_STA);
  WiFiManager wm;
  wm.setConfigPortalTimeout(300);
  bool ok = wm.autoConnect("AIUsage-RLCD");
  if (!ok) {
    gLink = LinkState::Offline;
    snprintf(gLastErr, sizeof(gLastErr), "portal timeout");
    Serial.println("WiFi portal failed");
    radioOff();
    return;
  }
  Serial.printf("WiFi OK %s\n", WiFi.localIP().toString().c_str());
}

// ---- buttons ----
static void handleButton(uint32_t now) {
  int b = digitalRead(BTN_BOOT);

  if (gLastBtn == HIGH && b == LOW) {
    gBtnDownMs = now;
    gLongPressFired = false;
  }

  if (b == LOW && gBtnDownMs && !gLongPressFired && (now - gBtnDownMs >= LONG_PRESS_MS)) {
    gLongPressFired = true;
    if (gPollBusy) {
      // A poll owns the radio right now; run the portal right after it
      // finishes (loop() picks gPortalPending up in servicePollResult).
      gPortalPending = true;
      Serial.println("BOOT long-press → WiFi portal (queued, poll running)");
    } else {
      Serial.println("BOOT long-press → WiFi portal");
      startWifiPortal();
    }
    gBtnDownMs = 0;
    // portal returns later; restart auto-page so it doesn't immediately flip
    gLastPageChange = millis();
  }

  if (gLastBtn == LOW && b == HIGH) {
    uint32_t held = gBtnDownMs ? (now - gBtnDownMs) : 0;
    if (!gLongPressFired && held >= 30 && held < LONG_PRESS_MS) {
      // manual flip: page immediately; deferred poll after 5s of inactivity
      gLastManualFlip = now;
      advancePage(now, "BOOT");
    }
    gBtnDownMs = 0;
    gLongPressFired = false;
  }

  gLastBtn = b;

  // KEY (GPIO18): short press → jump directly to KEY_PAGE (Claude chart), same deferred-poll
  // behaviour as a BOOT flip. No long-press action.
  int k = digitalRead(BTN_KEY);
  if (gLastKey == HIGH && k == LOW) gKeyDownMs = now;
  if (gLastKey == LOW && k == HIGH) {
    uint32_t held = gKeyDownMs ? (now - gKeyDownMs) : 0;
    if (held >= 30) {
      gLastManualFlip = now;
      showPage(now, KEY_PAGE, "KEY");
    }
    gKeyDownMs = 0;
  }
  gLastKey = k;
}

// ---- setup / loop ----
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println();
  Serial.println("aiusage_home: boot (P0-P8 / 5m page / 15m poll / bg-poll / radio-off)");

  gPollMutex = xSemaphoreCreateMutex();

  pinMode(BTN_BOOT, INPUT_PULLUP);
  gLastBtn = digitalRead(BTN_BOOT);
  pinMode(BTN_KEY, INPUT_PULLUP);
  gLastKey = digitalRead(BTN_KEY);
  analogReadResolution(12);

  SPI.begin(RLCD_SCK, -1, RLCD_MOSI, RLCD_CS);
  u8g2.begin();
  u8g2.setBusClock(24000000);
  drawStatusScreen("AI USAGE", "BOOT = pages", "hold 3s = WiFi");

  connectWiFi();

  if (WiFi.status() == WL_CONNECTED) {
    configTime(8 * 3600, 0, "pool.ntp.org", "time.nist.gov", "ntp.aliyun.com");
    struct tm t;
    getLocalTime(&t, 5000);
  } else {
    gLink = LinkState::Offline;
    radioOff();
  }

  render();
  noteDrawnMinute();
  gLastPoll = gLastRender = gLastPageChange = millis();
  // First poll runs in the background; the screen is already up and BOOT
  // stays responsive during the Wi-Fi connect + stream scan.
  if (WiFi.status() == WL_CONNECTED || secretsConfigured()) startPollAsync(false);
  Serial.println("aiusage_home: setup done");
}

void loop() {
  uint32_t now = millis();
  handleButton(now);

  bool busySetup = (gLink == LinkState::WifiSetup || gLink == LinkState::Connecting
                    || gLink == LinkState::Booting);
  bool pollRunning = gPollBusy;

  // Publish finished background poll results (snapshot swap + optional UPD).
  // 304 returns false (nothing to draw) but still frees the radio. A long-press
  // queued mid-poll must open the portal on that finish too, or it waits until
  // some later poll actually changes the payload.
  bool published = servicePollResult(now);
  bool notModified = gPollConsumedNotModified;
  gPollConsumedNotModified = false;
  if (published) {
    render();
    noteDrawnMinute();
    gLastRender = now;
  }
  if (gPortalPending && (published || notModified)) {
    gPortalPending = false;
    Serial.println("BOOT long-press → WiFi portal (after poll)");
    startWifiPortal();
    gLastPageChange = millis();
  }

  // Auto page flip every AUTO_PAGE_MS; BOOT short-press resets the timer via advancePage.
  if (!busySetup && (now - gLastPageChange >= AUTO_PAGE_MS)) {
    advancePage(now, "auto");
  }

  // Deferred poll: if user manually flipped and then stayed on the same page
  // for 5 seconds, fetch cloud data in the background (page keeps flipping).
  static const uint32_t MANUAL_POLL_DELAY_MS = 5000;  // 2026-11-27: 10s → 5s
  if (gLastManualFlip && !busySetup && !gPollBusy
      && (now - gLastManualFlip >= MANUAL_POLL_DELAY_MS)) {
    gLastManualFlip = 0;  // one-shot
    Serial.println("deferred poll: 5s idle after manual flip");
    startPollAsync(true);
    gLastPoll = now;
  } else if (!gPollBusy && (now - gLastPoll >= POLL_MS)) {
    startPollAsync(false);
    gLastPoll = now;
  }

  // SYNC badge edge: poll just started → repaint to show it.
  static bool sPrevPollBusy = false;
  if (pollRunning && !sPrevPollBusy && !busySetup) {
    render();
    gLastRender = now;
  }
  sPrevPollBusy = pollRunning;

  if (minuteChanged()) {
    // Clock/battery: full redraw only when local minute ticks
    render();
    gLastRender = now;
  } else if (gLastDrawnMinuteKey < 0 && (now - gLastRender >= RENDER_MS)) {
    // No NTP yet: occasional redraw so UI is not frozen forever
    render();
    gLastRender = now;
  }

  // Clear update badge after timeout
  if (gShowUpdateBadge && (int32_t)(now - gUpdateBadgeUntil) >= 0) {
    gShowUpdateBadge = false;
    render();
    gLastRender = now;
  }

  delay(50);
}
