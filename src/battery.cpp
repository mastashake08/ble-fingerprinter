// ---------------------------------------------------------------------------
// battery.cpp — see battery.h for wiring.
// ---------------------------------------------------------------------------
#include "battery.h"
#include "config.h"
#include <Arduino.h>

static volatile uint16_t s_mv = 0;
static volatile uint8_t  s_pct = 0;
static uint32_t          s_last = 0;
static float             s_ema = 0;

// Typical single-cell LiPo resting voltage -> state of charge.
static uint8_t lipoPercent(uint16_t mv) {
  static const uint16_t V[] = {3300, 3500, 3600, 3700, 3750, 3800, 3850, 3900, 4000, 4100, 4200};
  static const uint8_t  P[] = {   0,    5,   10,   20,   30,   40,   50,   60,   75,   90,  100};
  if (mv <= V[0]) return 0;
  for (size_t i = 1; i < sizeof(V) / sizeof(V[0]); ++i)
    if (mv <= V[i]) return P[i - 1] + (uint32_t)(P[i] - P[i - 1]) * (mv - V[i - 1]) / (V[i] - V[i - 1]);
  return 100;
}

namespace Battery {

void begin() {
#if BATTERY_ADC_PIN >= 0
  analogSetPinAttenuation(BATTERY_ADC_PIN, ADC_11db);
  s_last = millis() - BATTERY_SAMPLE_MS;   // sample on the first update()
#endif
}

void update() {
#if BATTERY_ADC_PIN >= 0
  uint32_t now = millis();
  if (now - s_last < BATTERY_SAMPLE_MS) return;
  s_last = now;
  uint32_t acc = 0;
  for (int i = 0; i < 16; ++i) acc += analogReadMilliVolts(BATTERY_ADC_PIN);
  float mv = (acc / 16.0f) * BATTERY_DIVIDER_RATIO;
  s_ema = (s_ema < 1.0f || fabsf(mv - s_ema) > 400.0f) ? mv : s_ema * 0.8f + mv * 0.2f;
  s_mv  = (uint16_t)s_ema;
  s_pct = lipoPercent(s_mv);
#endif
}

bool     present()    { return s_mv >= BATTERY_MIN_PRESENT_MV; }
uint16_t millivolts() { return s_mv; }
uint8_t  percent()    { return s_pct; }

}  // namespace Battery
