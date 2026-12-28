#pragma once
// ---------------------------------------------------------------------------
// watch_ui.h — on-watch touchscreen UI for the LilyGo T-Watch S3 (HAS_TOUCH_UI).
//
// Swipe left/right between pages, drag lists up/down, tap to open:
//   Home      counts per device class, Following-alert banner (tap = list)
//   Devices   filterable list (All / Trackers / Surveillance / Alerts) -> detail
//             -> Track: full-screen Geiger meter with haptic ticks
//   Drones    Remote ID drones -> position, height, speed, pilot location
//   LoRa      Reticulum address (+ QR), radio status, Announce, radio on/off
//   Settings  moving / eco mode, alert vibration, brightness, screen timeout,
//             Wi-Fi wake / reset, touch orientation
// New Following alerts and drones wake the screen and vibrate.
// The crown (PMU power key) wakes the screen; on a page it returns Home.
// Runs in its own task; never blocks the scanner.
// ---------------------------------------------------------------------------
#include <stdint.h>

namespace WatchUi {
  void begin();
  void setTzOffsetMin(int16_t minutes);   // local time for the clock (from the dashboard)
  bool serialCommand(const char* line);   // "touch flip", "screen on"
}
