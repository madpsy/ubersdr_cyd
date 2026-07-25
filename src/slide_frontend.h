#pragma once

#include "slide_base.h"

// SDR front-end slide: sample rate + usable bandwidth banner, RF gain-stage
// cards (AGC / gain / attenuation) and the live IF level in dBFS with the
// equivalent antenna-port power in dBm.
// Hidden when the server does not expose /api/frontend-status.
class FrontendSlide : public Slide {
 public:
  const char* name() const override { return "FRONTEND"; }
  void draw(TFT_eSPI& tft, const UberSDRSnapshot& snap, bool full) override;
  bool hasData(const UberSDRSnapshot& snap) const override {
    return snap.feValid;
  }

  // IF level and the AGC-driven gain move on every poll, so opt in to live
  // refresh — the slide repaints as soon as any displayed value changes.
  String dataKey(const UberSDRSnapshot& snap) const override {
    if (!snap.feValid) return "";
    char buf[64];
    snprintf(buf, sizeof(buf), "%lu/%d/%.1f/%.1f/%.2f/%.2f",
             (unsigned long)snap.feSampRateHz,
             snap.feRfAgc ? 1 : 0,
             snap.feRfGain, snap.feRfAtten,
             snap.feIfPower, snap.feInputPowerDbm);
    return String(buf);
  }
};
