#pragma once
// ---------------------------------------------------------------------------
// lora_radio.h — SX1262 driver (RadioLib) plus each board's RF front end.
//
//   Heltec V4: GC1109 (V4.2) or KCT8103L (V4.3) front end with PA and LNA,
//              detected at boot. Output power is the power at the antenna
//              connector: the chip is driven ~7-13 dB lower to account for
//              the PA gain (tables measured by Meshtastic).
//   T-Watch S3: bare SX1262, powered from the PMU (board_twatch_s3.cpp).
//
// Used only from the Reticulum task (rns_node.cpp), so it isn't thread-safe.
//
// NEVER transmit without an antenna attached: the Heltec PA can be damaged.
// ---------------------------------------------------------------------------
#include <stdint.h>
#include <stddef.h>

namespace LoraRadio {

struct Settings {
  float   freqMhz;
  float   bwKhz;
  uint8_t sf;        // 5..12
  uint8_t cr;        // 5..8 (4/5 .. 4/8)
  int8_t  txDbm;     // at the antenna connector
};

bool begin(const Settings& s);          // power the front end, init the chip, start RX
bool apply(const Settings& s);          // retune live (returns false and keeps the old settings on error)
bool online();
const char* frontEnd();                 // "GC1109", "KCT8103L", "none"

// Blocking transmit of one LoRa frame (<= 255 bytes). Waits for a clear
// channel first (CAD, a few random backoffs). Returns false on error.
bool transmit(const uint8_t* data, size_t len);

// Receive: poll available(), then read(). Returns the frame length (0 = none).
bool   available();
size_t read(uint8_t* buf, size_t max, float& rssi, float& snr);

uint32_t airtimeMs(size_t len);          // time on air for a frame of len bytes
float    bitrate();                      // bits/s for the current settings
int8_t   chipDbmFor(int8_t outDbm);      // chip setting used for an output power

}  // namespace LoraRadio
