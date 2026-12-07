#pragma once
// ---------------------------------------------------------------------------
// sd_logger.h — MicroSD CSV logging (XIAO ESP32-S3 Sense expansion board).
//
// Compiled in with -DENABLE_SD_LOGGING (on by default in platformio.ini). The
// card is detected at boot: if none is present the SPI bus is released and
// GPIO21 goes back to being the status LED.
//
// Each boot is a new session in SD_LOG_DIR:
//   sNNNN_devices.csv  one row per device seen, every SD_SNAPSHOT_MS
//   sNNNN_alerts.csv   one row per newly raised FOLLOWING alert
// Wall-clock time comes from the dashboard (phone time on connect); rows
// written before that carry only uptime.
// ---------------------------------------------------------------------------
#include <stdint.h>

namespace SdLogger {
  bool begin();                      // true if a card was found and the session files created
  void update();                     // call from loop(); writes happen outside the registry lock
  bool active();                     // card present and writable
  uint16_t session();
  uint32_t rowsWritten();

  void setWallClock(uint32_t epochS);   // thread-safe; from the dashboard
  uint32_t wallClock();                 // 0 if unknown
}
