#pragma once
// ---------------------------------------------------------------------------
// sd_logger.h — MicroSD CSV logging (XIAO ESP32-S3 Sense expansion board).
//
// Compiled in with -DENABLE_SD_LOGGING (on by default in platformio.ini). The
// card is detected at boot: if none is present the SPI bus is released and
// GPIO21 stays the status LED. A card inserted later is picked up by the
// dashboard's "Retry SD" button or the serial command "sd".
//
// Each boot is a new session in SD_LOG_DIR:
//   sNNNN_devices.csv  one row per device seen, every SD_SNAPSHOT_MS
//   sNNNN_alerts.csv   one row per newly raised FOLLOWING alert
//   sNNNN_drones.csv   one row per Remote ID drone, every SD_SNAPSHOT_MS
// Wall-clock time comes from the dashboard (phone time on connect); rows
// written before that carry only uptime.
//
// Mount / unmount / writes happen on the Arduino loop task only. Listing,
// downloading and deleting log files (web server task) rely on FatFs's own
// volume lock and are only allowed while the card is logging.
// ---------------------------------------------------------------------------
#include <stdint.h>
#include <stddef.h>
#include <ArduinoJson.h>

namespace fs { class FS; }

enum class SdState : uint8_t {
  Off,        // compiled out (no ENABLE_SD_LOGGING)
  NoCard,     // nothing answered on the SD bus
  NotFat,     // a card answered but has no FAT volume (exFAT / NTFS / APFS / blank)
  Logging,    // mounted, session files open for append
  Error,      // mounted, but writes failed (card removed, full or read-only)
};

namespace SdLogger {
  bool begin();                      // loop task: true if a card was found and the session files created
  void update();                     // loop task: writes happen outside the registry lock
  bool active();                     // card present and writable
  bool mounted();                    // GPIO21 is SD chip-select (LED must stay off)
  SdState state();
  const char* stateName();           // "off" | "none" | "notfat" | "logging" | "error"
  uint32_t cardMb();                 // 0 if unknown
  uint16_t session();
  uint32_t rowsWritten();

  // Dashboard "Retry SD": any task posts, the loop task applies.
  void requestRetry();
  bool takeRetryRequest();

  // Log files (web server task). All return false / 0 unless active().
  size_t listLogs(JsonArray out);                          // [{n: name, s: bytes, cur: bool}]
  bool logPath(const char* name, char* out, size_t outSize);   // validated name -> full path
  bool deleteLog(const char* name);                        // refuses the current session's files
  fs::FS* filesystem();

  void setWallClock(uint32_t epochS);   // thread-safe; from the dashboard
  uint32_t wallClock();                 // 0 if unknown
}
