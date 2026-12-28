#pragma once
// ---------------------------------------------------------------------------
// oled_status.h — status screen on the Heltec V4's 128x64 OLED (HAS_OLED).
//
// Pages, cycled with a short press of PRG (BOOT):
//   1 Status    alert banner, counts per device class, LoRa line
//   2 Alerts    Following devices, then trackers / surveillance, strongest first
//   3 LoRa      radio settings, LXMF address, RX/TX, operators
//   4 Wi-Fi     network name, security, AP state, modes
// A new Following alert jumps to page 1 and flashes the screen. In Eco mode the
// screen turns off after OLED_ECO_TIMEOUT_MS without a press; PRG or an alert
// turns it back on (the first press only wakes it).
// ---------------------------------------------------------------------------

namespace OledStatus {
  void begin();     // own task
}
