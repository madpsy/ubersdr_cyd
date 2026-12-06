#include "slide_frontend.h"

namespace {

// Yellow for a weak IF level.  Kept local rather than added to the shared
// palette: this slide is the only place that distinguishes "low but harmless"
// from the amber used for genuine warnings.
constexpr uint16_t kColLevelLow = 0xFFE0;   // yellow

// The dBFS window the level bar spans.  0 dBFS is ADC full scale.
constexpr float kIfPowerMinDbfs = -50.0f;
constexpr float kIfPowerMaxDbfs = 0.0f;

// IF level colouring (dBFS, always negative):
//   >= -6         orange — approaching full scale, clipping risk
//   -45 .. -6     green  — healthy operating window
//   <  -45        yellow — weak input, front end under-driven
// (as UberSDR's own IF power check, admin.go ifPowerHotDBFS)
uint16_t ifPowerColor(float dbfs) {
  if (dbfs >= -6.0f) return kColWarn;
  if (dbfs >= -45.0f) return kColGood;
  return kColLevelLow;
}

// Draw one gain-stage card: label on top, value below, coloured.
void drawStageCard(TFT_eSPI& tft, int16_t x, int16_t y, int16_t w, int16_t h,
                   const char* label, const char* value, uint16_t valueCol) {
  drawCard(tft, x, y, w, h);
  const int16_t cx = x + w / 2;
  drawText(tft, label, cx, y + 4,  2, kColMuted, TC_DATUM);
  drawText(tft, value, cx, y + 18, 4, valueCol,  TC_DATUM);
}

}  // namespace

// Layout (content area y = 24..220, height = 196):
//
//   Title "SDR FRONTEND"                                         y≈24
//
//   Banner  "SAMPLE RATE / 64.80 MSPS"      "max 32.4 MHz"       y=62  (h=40)
//
//   Cards   "RF AGC"   "RF GAIN"   "RF ATTEN"                    y=106 (h=46)
//             ON         34.0         0.0
//
//   IF card "IF POWER"                        -23.97 dBFS        y=156 (h=62)
//           "-50 .. 0 dBFS"                  (-56.57 dBm)
//           [═════════ level bar ═════════]
//
void FrontendSlide::draw(TFT_eSPI& tft, const UberSDRSnapshot& snap, bool full) {
  (void)full;
  slideTitle(tft, "SDR FRONTEND");

  if (!snap.feValid) {
    drawText(tft, "waiting for data...", kScreenW / 2, kContentY + 90, 2,
             kColMuted, TC_DATUM);
    return;
  }

  const int16_t margin = 8;
  const int16_t fullW  = kScreenW - 2 * margin;   // 304

  // ── Sample-rate banner ──────────────────────────────────────────────────────
  // A real-sampling front end digitises 0..Fs/2, so the usable RF span is half
  // the sample rate; a complex (I/Q) front end covers the full Fs.
  {
    const int16_t y = kContentY + 38;   // 62
    const int16_t h = 40;
    drawCard(tft, margin, y, fullW, h);

    const float mhz = snap.feSampRateHz / 1000000.0f;
    char rateBuf[20];
    snprintf(rateBuf, sizeof(rateBuf), "%.2f MSPS", mhz);
    drawText(tft, "SAMPLE RATE", margin + 8, y + 4,  1, kColMuted,  TL_DATUM);
    drawText(tft, rateBuf,       margin + 8, y + 13, 4, kColAccent, TL_DATUM);

    char maxBuf[20];
    snprintf(maxBuf, sizeof(maxBuf), "max %.1f MHz",
             snap.feIsReal ? mhz / 2.0f : mhz);
    drawText(tft, maxBuf, margin + fullW - 8, y + h / 2, 2, kColMuted, MR_DATUM);
  }

  // ── RF gain-stage cards ─────────────────────────────────────────────────────
  {
    const int16_t y    = kContentY + 82;   // 106
    const int16_t h    = 46;
    const int16_t gap  = 6;
    const int16_t cardW = (fullW - 2 * gap) / 3;   // 97

    char gainBuf[10];
    snprintf(gainBuf, sizeof(gainBuf), "%.1f", snap.feRfGain);
    char attenBuf[10];
    snprintf(attenBuf, sizeof(attenBuf), "%.1f", snap.feRfAtten);

    drawStageCard(tft, margin, y, cardW, h, "RF AGC",
                  snap.feRfAgc ? "ON" : "OFF",
                  snap.feRfAgc ? kColGood : kColMuted);
    drawStageCard(tft, margin + cardW + gap, y, cardW, h, "RF GAIN",
                  gainBuf, kColText);
    // Amber when attenuation is engaged — it directly costs sensitivity.
    drawStageCard(tft, margin + 2 * (cardW + gap), y, cardW, h, "RF ATTEN",
                  attenBuf,
                  snap.feRfAtten > 0.0f ? kColAccent2 : kColText);
  }

  // ── IF level card ───────────────────────────────────────────────────────────
  {
    const int16_t y = kContentY + 132;   // 156
    const int16_t h = 62;
    drawCard(tft, margin, y, fullW, h);

    const uint16_t col = ifPowerColor(snap.feIfPower);

    drawText(tft, "IF POWER", margin + 8, y + 4, 2, kColMuted, TL_DATUM);

    char dbfsBuf[20];
    snprintf(dbfsBuf, sizeof(dbfsBuf), "%.1f dBFS", snap.feIfPower);
    drawText(tft, dbfsBuf, margin + fullW - 8, y + 2, 4, col, TR_DATUM);

    char dbmBuf[20];
    snprintf(dbmBuf, sizeof(dbmBuf), "(%.2f dBm)", snap.feInputPowerDbm);
    drawText(tft, dbmBuf, margin + fullW - 8, y + 28, 2, kColMuted, TR_DATUM);

    // Bar scale hint — sits in the gap left of the dBm reading.
    char scaleBuf[20];
    snprintf(scaleBuf, sizeof(scaleBuf), "%.0f .. %.0f dBFS",
             kIfPowerMinDbfs, kIfPowerMaxDbfs);
    drawText(tft, scaleBuf, margin + 8, y + 28, 1, kColMuted, TL_DATUM);

    // Level bar: empty at kIfPowerMinDbfs, full at 0 dBFS (ADC full scale).
    // drawBar() clamps, so levels outside the window simply peg the ends.
    const float ratio = (snap.feIfPower - kIfPowerMinDbfs) /
                        (kIfPowerMaxDbfs - kIfPowerMinDbfs);
    drawBar(tft, margin + 8, y + 46, fullW - 16, 14, ratio, col);
  }
}
