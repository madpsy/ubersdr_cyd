#include "slideshow.h"

#include <TFT_eSPI.h>
#include <WiFi.h>
#include <time.h>

#include "slide_antenna.h"
#include "slide_base.h"
#include "slide_bands.h"
#include "slide_frontend.h"
#include "slide_gpsdo.h"
#include "slide_health.h"
#include "slide_load.h"
#include "slide_ranking.h"
#include "slide_spaceweather.h"
#include "slide_spectrum.h"
#include "slide_users.h"
#include "slide_weather.h"
#include "ubersdr_api.h"

namespace {

// ── Slide registry ────────────────────────────────────────────────────────────
// Add new slides here.  Order defines the rotation order.
UsersSlide        s_users;
LoadSlide         s_load;
BandsSlide        s_bands;
SpaceWeatherSlide s_space;
WeatherSlide      s_weather;
AntennaSlide      s_antenna;
SpectrumSlide     s_spectrum;
RankingSlide      s_ranking;
FrontendSlide     s_frontend;
GpsdoSlide        s_gpsdo;
HealthSlide       s_health;

Slide* const kSlides[] = {
  &s_users,
  &s_load,
  &s_bands,
  &s_ranking,
  &s_spectrum,
  &s_space,
  &s_weather,
  &s_antenna,
  &s_frontend,
  &s_gpsdo,
  &s_health,
};
constexpr int kSlideCount = sizeof(kSlides) / sizeof(kSlides[0]);

// ── Tunables ──────────────────────────────────────────────────────────────────
constexpr uint32_t kAutoAdvanceMs = 8000;   // 8 s per slide
constexpr uint32_t kClockTickMs   = 1000;   // header clock refresh

// ── State ─────────────────────────────────────────────────────────────────────
TFT_eSPI* s_tft = nullptr;

// Single snapshot copy that lives in BSS (static storage), refreshed once per
// public entry point.  Keeping it here — rather than on the stack — prevents
// the ~6 KB UberSDRSnapshot from being allocated multiple times simultaneously
// on the Arduino loopTask stack (default 8 KB), which caused stack-canary
// watchpoint panics on Core 1.
UberSDRSnapshot s_snap;

int      s_current       = 0;        // index into kSlides
int      s_page          = 0;        // current page within a multi-page slide
bool     s_paused        = false;    // auto-advance paused by centre tap
bool     s_fullRedraw    = true;     // draw chrome + content next frame
uint32_t s_slideStartMs  = 0;        // millis() when current slide began
uint32_t s_pageStartMs   = 0;        // millis() when current page began
uint32_t s_lastClockMs   = 0;        // last header-clock refresh
uint32_t s_lastDataMs    = 0;        // lastSuccessMs seen at last content draw (placeholder upgrade)
String   s_lastDataKey;              // dataKey() value seen at last content draw (live refresh)
uint32_t s_lastSessionsPriorityMs = 0; // last time we requested a fast sessions poll
bool     s_drewPlaceholder = false;  // current slide was drawn without data
String   s_lastClockStr;             // last drawn HH:MM:SS to avoid flicker
String   s_lastUsersStr;             // last drawn "N/max" user count
String   s_lastHealthStr;            // last drawn health indicator to avoid flicker
String   s_lastIpStr;                // last drawn IP address in footer

// ── Slide selection helpers ───────────────────────────────────────────────────
bool slideVisible(int idx, const UberSDRSnapshot& snap) {
  return kSlides[idx]->hasData(snap);
}

// Find the next visible slide index in the given direction (+1 / -1).
// Falls back to the current index if none are visible.
int nextVisible(int from, int dir, const UberSDRSnapshot& snap) {
  for (int i = 0; i < kSlideCount; ++i) {
    from = (from + dir + kSlideCount) % kSlideCount;
    if (slideVisible(from, snap)) return from;
  }
  return from;  // nothing visible — stay put
}

// ── Chrome (header + footer) ──────────────────────────────────────────────────
void drawHeader(const UberSDRSnapshot& snap, bool full) {
  TFT_eSPI& tft = *s_tft;

  if (full) {
    tft.fillRect(0, 0, kScreenW, kHeaderH, kColPanel);
    tft.drawFastHLine(0, kHeaderH - 1, kScreenW, kColCardHi);

    // Brand label + callsign (left).  Health dot is drawn in the live section
    // below so it updates without a full redraw.
    tft.setTextDatum(ML_DATUM);
    tft.setTextColor(kColText, kColPanel);
    tft.drawString("UberSDR", 20, kHeaderH / 2, 2);
    int16_t brandRight = 20 + tft.textWidth("UberSDR", 2);
    if (snap.callsign.length()) {
      tft.setTextColor(kColAccent2, kColPanel);   // amber
      tft.drawString(snap.callsign, brandRight + 8, kHeaderH / 2, 2);
    }

    s_lastClockStr  = "";   // force clock repaint
    s_lastUsersStr  = "";   // force users-chip repaint
    s_lastHealthStr = "";   // force health dot repaint
  }

  // ── Health status dot (far left, replaces the old static accent dot) ─────────
  // Green  circle + checkmark = ok (or no data yet → muted)
  // Amber  circle + "!"       = warning
  // Red    circle + "!"       = critical
  // Redrawn in-place whenever the health state changes.
  {
    char hkey[4];
    if (!snap.healthValid) {
      hkey[0] = 'n'; hkey[1] = '\0';
    } else {
      hkey[0] = '0' + snap.healthOverall; hkey[1] = '\0';
    }
    String healthStr(hkey);
    if (healthStr != s_lastHealthStr || full) {
      const int16_t cx = 10;
      const int16_t cy = kHeaderH / 2;
      tft.fillRect(cx - 6, 2, 14, kHeaderH - 4, kColPanel);   // clear slot

      if (!snap.healthValid) {
        tft.drawCircle(cx, cy, 5, kColMuted);   // hollow ring = no data yet
      } else if (snap.healthOverall == 2) {
        tft.fillCircle(cx, cy, 5, kColBad);     // solid red = critical
      } else if (snap.healthOverall == 1) {
        tft.fillCircle(cx, cy, 5, kColWarn);    // solid amber = warning
      } else {
        tft.fillCircle(cx, cy, 5, kColGood);    // solid green = ok
      }
      s_lastHealthStr = healthStr;
    }
  }

  // ── Users chip — live "N/max" with a tiny person glyph.
  // Redrawn in place whenever the count changes.
  String usersStr;
  if (snap.usersValid) {
    char ub[16];
    if (snap.maxSessions > 0) {
      snprintf(ub, sizeof(ub), "%d/%d", snap.userCount, snap.maxSessions);
    } else {
      snprintf(ub, sizeof(ub), "%d", snap.userCount);
    }
    usersStr = ub;
  }
  if (usersStr != s_lastUsersStr || full) {
    const int16_t ux = 132;              // icon left edge
    const int16_t cy = kHeaderH / 2;
    tft.fillRect(ux - 2, 2, 188 - ux, kHeaderH - 4, kColPanel);
    if (usersStr.length()) {
      const uint16_t uc =
          (snap.userCount >= snap.maxSessions && snap.maxSessions > 0)
              ? kColWarn : kColGood;
      // Person glyph: head + shoulders.
      tft.fillCircle(ux + 4, cy - 4, 2, uc);
      tft.fillRoundRect(ux, cy - 1, 9, 6, 3, uc);
      tft.setTextDatum(ML_DATUM);
      tft.setTextColor(uc, kColPanel);
      tft.drawString(usersStr, ux + 13, cy, 2);
    }
    s_lastUsersStr = usersStr;
  }

  // ── Live clock (right) ──
  // Show the UberSDR instance's LOCAL time when we know its UTC offset
  // (receiver.timezone_offset, DST-adjusted minutes); otherwise fall back to
  // UTC.  We add the offset to the epoch and format with gmtime so no local
  // TZ database is needed on the ESP32.
  String clockStr = "--:--:--";
  const time_t now = time(nullptr);
  if (now > 1704067200) {   // valid time
    time_t shown = now;
    if (snap.tzValid) shown += static_cast<time_t>(snap.tzOffsetMinutes) * 60;
    tm t;
    gmtime_r(&shown, &t);
    char buf[12];
    strftime(buf, sizeof(buf), "%H:%M:%S", &t);
    clockStr = buf;
  }

  if (clockStr != s_lastClockStr || full) {
    // Clear the clock region then redraw.
    const int16_t clkW = 96;
    tft.fillRect(kScreenW - clkW - 6, 2, clkW + 4, kHeaderH - 4, kColPanel);
    tft.setTextDatum(MR_DATUM);
    const uint16_t clkCol = (WiFi.status() == WL_CONNECTED) ? kColAccent : kColMuted;
    tft.setTextColor(clkCol, kColPanel);
    tft.drawString(clockStr, kScreenW - 6, kHeaderH / 2, 4);
    s_lastClockStr = clockStr;
  }
}

void drawFooter(bool full) {
  TFT_eSPI& tft = *s_tft;
  const int16_t y  = kScreenH - kFooterH;
  const int16_t cy = y + kFooterH / 2;

  if (full) {
    tft.fillRect(0, y, kScreenW, kFooterH, kColPanel);
    tft.drawFastHLine(0, y, kScreenW, kColCardHi);

    tft.setTextColor(kColMuted, kColPanel);
    tft.setTextDatum(ML_DATUM);
    tft.drawString("< prev", 8, cy, 2);

    tft.setTextDatum(MR_DATUM);
    tft.drawString("next >", kScreenW - 8, cy, 2);

    s_lastIpStr = "";   // force IP + counter repaint below
  }

  // Centre zone: slide counter (left-of-centre) + IP (right-of-centre).
  // Both are live-updated in-place on every clock tick.
  // Counter: "3/10  auto" or "3/10  paused" — centred around x=90.
  {
    char counter[20];
    snprintf(counter, sizeof(counter), "%d/%d  %s",
             s_current + 1, kSlideCount,
             s_paused ? "paused" : "auto");
    const String counterStr(counter);

    // IP string (or "--" when not connected).
    const String rawIp = WiFi.localIP().toString();
    const String ipStr = (rawIp == "(IP unset)" || WiFi.status() != WL_CONNECTED)
                         ? "--" : rawIp;

    // Combine into one change-key so both repaint together.
    const String key = counterStr + "|" + ipStr;
    if (key != s_lastIpStr) {
      // Clear the middle zone (between "< prev" and "next >").
      constexpr int16_t kMidX = 52;
      constexpr int16_t kMidW = kScreenW - 104;   // 216 px
      tft.fillRect(kMidX, y + 2, kMidW, kFooterH - 4, kColPanel);

      // Counter — left-aligned in the middle zone.
      tft.setTextColor(kColMuted, kColPanel);
      tft.setTextDatum(ML_DATUM);
      tft.drawString(counterStr, kMidX + 2, cy, 2);

      // IP — right-aligned in the middle zone.
      const uint16_t ipCol = (WiFi.status() == WL_CONNECTED) ? kColAccent : kColMuted;
      tft.setTextColor(ipCol, kColPanel);
      tft.setTextDatum(MR_DATUM);
      tft.drawString(ipStr, kMidX + kMidW - 2, cy, 2);

      s_lastIpStr = key;
    }
  }
}

void clearContent() {
  s_tft->fillRect(kContentX, kContentY, kContentW, kContentH, kColBg);
}

}  // namespace

// ── Public API ────────────────────────────────────────────────────────────────

void slideshowBegin(TFT_eSPI& tft) {
  s_tft = &tft;
  s_current = 0;
  s_paused = false;
  s_fullRedraw = true;
  s_slideStartMs = millis();
  s_lastClockMs = 0;
  s_lastDataMs = 0;
  s_lastDataKey   = "";
  s_lastClockStr  = "";
  s_lastUsersStr  = "";
  s_lastHealthStr = "";
  s_lastIpStr     = "";
  s_lastSessionsPriorityMs = 0;
}

void slideshowActivate() {
  getUberSDRSnapshot(s_snap);
  const UberSDRSnapshot& snap = s_snap;
  // Land on the first slide that has data.
  if (!slideVisible(s_current, snap)) {
    s_current = nextVisible(s_current, +1, snap);
  }
  s_page = 0;
  s_fullRedraw = true;
  s_paused = false;
  s_slideStartMs = millis();
  s_pageStartMs = s_slideStartMs;
}

bool slideshowDraw() {
  if (!s_tft) return false;
  getUberSDRSnapshot(s_snap);
  const UberSDRSnapshot& snap = s_snap;

  const bool full = s_fullRedraw;
  bool contentPainted = false;

  // Content repaint policy:
  //   1. Full redraw  — on slide/page transition (s_fullRedraw flag).
  //   2. Data upgrade — one-shot repaint when a placeholder slide gets real data.
  //   3. Live refresh — repaint when the slide's dataKey() changes (opt-in per slide).
  //      Only slides that override dataKey() (returning non-empty) participate.
  //      This avoids clearing+redrawing on every poll tick, preventing flicker.
  if (full) {
    clearContent();
    drawHeader(snap, true);
    drawFooter(true);
    kSlides[s_current]->setPage(s_page);
    kSlides[s_current]->draw(*s_tft, snap, true);
    s_lastDataMs  = snap.lastSuccessMs;
    s_lastDataKey = kSlides[s_current]->dataKey(snap);
    s_drewPlaceholder = !kSlides[s_current]->hasData(snap);
    contentPainted = true;
  } else if (s_drewPlaceholder && kSlides[s_current]->hasData(snap)) {
    // One-shot upgrade from placeholder to real data.
    clearContent();
    kSlides[s_current]->setPage(s_page);
    kSlides[s_current]->draw(*s_tft, snap, false);
    s_lastDataMs  = snap.lastSuccessMs;
    s_lastDataKey = kSlides[s_current]->dataKey(snap);
    s_drewPlaceholder = false;
    contentPainted = true;
  } else {
    // Live refresh: only for slides that opt in via dataKey().
    const String key = kSlides[s_current]->dataKey(snap);
    if (!key.isEmpty() && key != s_lastDataKey) {
      clearContent();
      kSlides[s_current]->setPage(s_page);
      kSlides[s_current]->draw(*s_tft, snap, false);
      s_lastDataMs  = snap.lastSuccessMs;
      s_lastDataKey = key;
      contentPainted = true;
    }
  }

  s_fullRedraw = false;
  return contentPainted;
}

void slideshowTick(bool allowAdvance) {
  if (!s_tft) return;
  const uint32_t nowMs = millis();

  // Refresh the shared snapshot once for this tick.  All helpers below use
  // s_snap by const-ref so the ~6 KB struct is never duplicated on the stack.
  getUberSDRSnapshot(s_snap);
  const UberSDRSnapshot& snap = s_snap;

  // Header clock tick + footer IP refresh (independent of auto-advance).
  if (nowMs - s_lastClockMs >= kClockTickMs) {
    s_lastClockMs = nowMs;
    drawHeader(snap, false);
    drawFooter(false);
  }

  // When paused on the Users slide, request an extra sessions poll every 6 s.
  // 6 s > kStepIntervalMs (2 s) so the bonus step always completes before the
  // next request, preventing back-to-back sessions polls that would starve
  // health and other endpoints.
  if (s_paused && strcmp(kSlides[s_current]->name(), "USERS") == 0) {
    constexpr uint32_t kFastPollMs = 6000;
    if (nowMs - s_lastSessionsPriorityMs >= kFastPollMs) {
      s_lastSessionsPriorityMs = nowMs;
      ubersdrApiRequestSessionsFastPoll();
    }
  }

  if (!allowAdvance) return;

  // Pages within the current slide share the kAutoAdvanceMs window.  Each page
  // gets an equal slice (minimum 2 s) so a multi-page slide still cycles at a
  // readable pace while the whole slide fits roughly in one auto-advance tick.
  // Page cycling runs even when paused — "pause" only stops slide-to-slide
  // advance, not sub-page rotation within the current slide.
  const int pages = kSlides[s_current]->pageCount(snap);
  if (pages > 1) {
    uint32_t perPage = kAutoAdvanceMs / static_cast<uint32_t>(pages);
    if (perPage < 2000) perPage = 2000;
    if (nowMs - s_pageStartMs >= perPage) {
      if (s_page + 1 < pages) {
        // Next page of the same slide — redraw content only.
        s_page++;
        s_pageStartMs = nowMs;
        s_fullRedraw = true;   // full content redraw for the new page
        return;
      }
      // Last page done — wrap back to page 0 when paused (stay on this slide).
      if (s_paused) {
        s_page = 0;
        s_pageStartMs = nowMs;
        s_fullRedraw = true;
        return;
      }
      // Not paused — fall through to advance to the next slide.
    } else {
      return;   // still within this page's time slice
    }
  } else if (nowMs - s_slideStartMs < kAutoAdvanceMs) {
    return;     // single-page slide, still within its window
  }

  if (s_paused) return;   // don't advance to the next slide while paused

  // Advance to the next visible slide.
  const int next = nextVisible(s_current, +1, snap);
  if (next != s_current) {
    s_current = next;
    s_fullRedraw = true;
  }
  s_page = 0;
  s_slideStartMs = nowMs;
  s_pageStartMs = nowMs;
}

void slideshowForceRedraw() {
  s_fullRedraw = true;
}

bool slideshowHandleTouch(uint16_t x, uint16_t y) {
  (void)y;
  getUberSDRSnapshot(s_snap);
  const UberSDRSnapshot& snap = s_snap;

  if (x < kScreenW / 3) {
    // Left third → previous slide.
    s_current = nextVisible(s_current, -1, snap);
    s_page = 0;
    s_fullRedraw = true;
    s_slideStartMs = millis();
    s_pageStartMs = s_slideStartMs;
  } else if (x > (kScreenW * 2) / 3) {
    // Right third → next page (if any) else next slide.
    const int pages = kSlides[s_current]->pageCount(snap);
    if (pages > 1 && s_page + 1 < pages) {
      s_page++;
    } else {
      s_current = nextVisible(s_current, +1, snap);
      s_page = 0;
    }
    s_fullRedraw = true;
    s_slideStartMs = millis();
    s_pageStartMs = s_slideStartMs;
  } else {
    // Centre → toggle pause and repaint footer state.
    s_paused = !s_paused;
    s_slideStartMs = millis();
    s_pageStartMs = s_slideStartMs;
    drawFooter(true);
    // When pausing on the Users slide, immediately request a fast sessions poll
    // so user data refreshes within ~2 s rather than waiting for the normal
    // round-robin (~24 s).  The fast-poll mechanism inserts a bonus step without
    // disrupting the round-robin, so health and other endpoints are not starved.
    if (s_paused &&
        strcmp(kSlides[s_current]->name(), "USERS") == 0) {
      ubersdrApiRequestSessionsFastPoll();
      s_lastSessionsPriorityMs = millis();   // prevent immediate re-trigger
    }
  }
  return true;
}
