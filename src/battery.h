#pragma once
// ---------------------------------------------------------------------------
// battery.h — LiPo voltage / percentage via an external divider on an ADC pin.
//
// The XIAO ESP32-S3 has no on-board battery sense, so wire two equal resistors
// (e.g. 2 x 200k) from BAT+ to GND with the midpoint on BATTERY_ADC_PIN.
// ---------------------------------------------------------------------------
#include <stdint.h>

namespace Battery {
  void     begin();
  void     update();          // call from loop(); samples every BATTERY_SAMPLE_MS
  bool     present();         // false if no divider/battery is detected
  uint16_t millivolts();      // battery voltage (after divider correction)
  uint8_t  percent();         // 0..100, LiPo discharge curve
}
