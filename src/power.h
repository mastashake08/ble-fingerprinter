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
// Wi-Fi name/password: set from the dashboard or serial console, saved to NVS.
// Holding BOOT for WIFI_RESET_HOLD_MS restores the config.h defaults.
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
  void requestStealth(bool on);                // stealth mode: status LED off (saved to NVS)
  void requestApWake();                        // same as a BOOT press: AP on (and kept on a while)
  uint32_t buttonPresses();                    // count of BOOT/PRG press edges (screen wake / OLED page button)
  // Change SoftAP credentials (saved to NVS, AP restarts). nullptr = keep that
  // field; "" password = open network. Returns false if the value is invalid
  // (SSID 1-32 chars; password empty or 8-63 printable ASCII).
  bool requestWifi(const char* ssid, const char* pass);
  void requestWifiReset();                     // back to config.h defaults (also: hold BOOT 5 s)

  bool eco();
  bool hidden();
  bool stealth();
  void ssidCopy(char out[33]);                 // thread-safe copy of the current SSID
  bool secured();                              // WPA2 password set
  bool apOn();
  uint32_t apIdleRemainingS();                 // seconds until eco AP shutdown (0 = n/a)
}
