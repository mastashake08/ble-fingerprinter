#pragma once
// ---------------------------------------------------------------------------
// power.h — Eco mode, SoftAP lifecycle (on-demand / hidden SSID), BOOT button.
//
// Eco mode (user toggle, saved to NVS):
//   * SoftAP switches off after ECO_AP_IDLE_MS with no dashboard client.
//     It comes back on when a FOLLOWING alert is raised or BOOT is pressed,
//     and stays on while any alert is active.
//   * BLE scan duty drops to ECO_SCAN_WINDOW_MS / ECO_SCAN_INTERVAL_MS
//     (full duty is restored while a Geiger lock is open).
//   * CPU runs at ECO_CPU_MHZ and Wi-Fi TX power is reduced.
//
// All radio/AP changes are applied from loop() (Power::update) so they happen
// on a single task; other tasks only post requests.
// ---------------------------------------------------------------------------
#include <stdint.h>

namespace Power {
  void begin();                                // load NVS settings, start AP, apply profile
  void update(uint16_t wsClients, uint16_t alerts);   // call from loop()
  void processDns();                           // captive-portal DNS (no-op while AP is off)

  // Thread-safe requests (applied on the next update()).
  void requestEco(bool on);
  void requestHidden(bool on);

  bool eco();
  bool hidden();
  bool apOn();
  uint32_t apIdleRemainingS();                 // seconds until eco AP shutdown (0 = n/a)
}
