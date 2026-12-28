// ---------------------------------------------------------------------------
// battery.cpp — see battery.h. Pins/method per board in board.h:
//   * ADC divider (XIAO: external; Heltec V4: on-board, gated by ADC_CTRL)
//   * PMU (T-Watch S3: AXP2101 fuel gauge, via board_twatch_s3.cpp)
// ---------------------------------------------------------------------------
#include "battery.h"
#include "config.h"
#include <Arduino.h>

static volatile uint16_t s_mv = 0;
static volatile uint8_t  s_pct = 0;
static volatile bool     s_charging = false;
static uint32_t          s_last = 0;
static float             s_ema = 0;

#if defined(BATTERY_USE_PMU)
// Implemented by the board support file (e.g. board_twatch_s3.cpp).
bool     boardPmuBattery(uint16_t& mv, uint8_t& pct, bool& charging);
#endif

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
#if !defined(BATTERY_USE_PMU) && BATTERY_ADC_PIN >= 0
  analogSetPinAttenuation(BATTERY_ADC_PIN, BATTERY_ADC_ATTEN);
#if BATTERY_ADC_CTRL_PIN >= 0
  pinMode(BATTERY_ADC_CTRL_PIN, OUTPUT);
  digitalWrite(BATTERY_ADC_CTRL_PIN, !BATTERY_ADC_CTRL_ON);   // divider off between samples
#endif
#endif
  s_last = millis() - BATTERY_SAMPLE_MS;   // sample on the first update()
}

void update() {
  uint32_t now = millis();
  if (now - s_last < BATTERY_SAMPLE_MS) return;
  s_last = now;
#if defined(BATTERY_USE_PMU)
  uint16_t mv; uint8_t pct; bool chg;
  if (boardPmuBattery(mv, pct, chg)) { s_mv = mv; s_pct = pct; s_charging = chg; }
  else s_mv = 0;
#elif BATTERY_ADC_PIN >= 0
#if BATTERY_ADC_CTRL_PIN >= 0
  digitalWrite(BATTERY_ADC_CTRL_PIN, BATTERY_ADC_CTRL_ON);
  delayMicroseconds(500);   // loop task only: let the divider settle
#endif
  uint32_t acc = 0;
  for (int i = 0; i < 16; ++i) acc += analogReadMilliVolts(BATTERY_ADC_PIN);
#if BATTERY_ADC_CTRL_PIN >= 0
  digitalWrite(BATTERY_ADC_CTRL_PIN, !BATTERY_ADC_CTRL_ON);
#endif
  float mv = (acc / 16.0f) * BATTERY_DIVIDER_RATIO;
  s_ema = (s_ema < 1.0f || fabsf(mv - s_ema) > 400.0f) ? mv : s_ema * 0.8f + mv * 0.2f;
  s_mv  = (uint16_t)s_ema;
  s_pct = lipoPercent(s_mv);
#endif
}

bool     present()    { return s_mv >= BATTERY_MIN_PRESENT_MV; }
uint16_t millivolts() { return s_mv; }
uint8_t  percent()    { return s_pct; }
bool     charging()   { return s_charging; }

}  // namespace Battery
