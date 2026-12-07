// ---------------------------------------------------------------------------
// sd_logger.cpp — see sd_logger.h.
// ---------------------------------------------------------------------------
#include "sd_logger.h"
#include "config.h"
#include "persistence.h"
#include "fingerprinter.h"
#include <Arduino.h>
#include <esp_heap_caps.h>

static volatile uint32_t s_epochAtSet = 0, s_millisAtSet = 0;

#ifdef ENABLE_SD_LOGGING
#include <SPI.h>
#include <SD.h>
#include <Preferences.h>

static bool           s_active = false;
static uint16_t       s_session = 0;
static uint32_t       s_rows = 0, s_lastSnap = 0;
static uint8_t        s_failures = 0;
static char           s_devPath[48], s_alertPath[48];
static TrackedDevice* s_snap = nullptr;     // PSRAM copy of the registry slice to write

static void csvText(File& f, const char* s) {
  f.write('"');
  for (; *s; ++s) {
    char c = *s;
    if (c == '"') f.write('"');
    f.write((c >= 0x20 && c < 0x7f) ? c : '?');
  }
  f.write('"');
}

static bool writeHeader(const char* path, const char* header) {
  File f = SD.open(path, FILE_WRITE);
  if (!f) return false;
  f.println(header);
  f.close();
  return true;
}

static void noteResult(bool ok) {
  if (ok) { s_failures = 0; return; }
  if (++s_failures >= 3) {
    s_active = false;
    Serial.println("[sd] write failed 3x — card removed? logging stopped");
  }
}

static void timeCols(File& f, uint32_t now) {
  f.printf("%lu,", (unsigned long)(now / 1000));
  uint32_t wall = s_epochAtSet ? s_epochAtSet + (now - s_millisAtSet) / 1000 : 0;
  if (wall) f.printf("%lu,", (unsigned long)wall); else f.write(',');
}

static void deviceCols(File& f, const TrackedDevice& d, uint32_t now) {
  char id[20];
  Persistence::displayId(d, id);
  DetectionEvent ev{};
  memcpy(ev.mac, d.mac, 6); ev.type = d.type; ev.flags = d.flags; ev.company_id = d.company_id;
  f.printf("%s,%s,", id, Fingerprinter::typeName(d.type));
  csvText(f, Fingerprinter::vendorFor(ev)); f.write(',');
  csvText(f, d.name); f.write(',');
  f.printf("%d,%d,%d,%d,%u,%lu,%lu,%d,%d,%d\n",
           d.last_rssi, (int)lroundf(d.rssi_ema), d.min_rssi, d.max_rssi,
           __builtin_popcount(d.bucket_flags),
           (unsigned long)((d.last_seen_ms - d.first_seen_ms) / 60000),
           (unsigned long)d.sighting_count,
           (d.flags & DF_RANDOM_ADDR) ? 1 : 0, d.is_following ? 1 : 0, d.user_ignored ? 1 : 0);
}

static constexpr const char* DEV_HEADER =
  "uptime_s,epoch_s,id,type,vendor,name,rssi,rssi_avg,min_rssi,max_rssi,buckets,duration_m,sightings,random,following,ignored";

static void writeSnapshot(uint32_t now) {
  // Copy devices seen since the last snapshot, then write without the lock.
  size_t n = 0;
  if (!Persistence::lock(pdMS_TO_TICKS(200))) return;
  TrackedDevice* reg = Persistence::registry();
  for (size_t i = 0; i < MAX_TRACKED_DEVICES; ++i)
    if (reg[i].key && now - reg[i].last_seen_ms <= SD_SNAPSHOT_MS) s_snap[n++] = reg[i];
  Persistence::unlock();
  if (!n) return;

  File f = SD.open(s_devPath, FILE_APPEND);
  if (!f) { noteResult(false); return; }
  for (size_t i = 0; i < n; ++i) { timeCols(f, now); deviceCols(f, s_snap[i], now); }
  f.close();
  s_rows += n;
  noteResult(true);
}

static void writeAlerts(uint32_t now) {
  TrackedDevice d;
  File f;
  while (Persistence::popNewAlert(d)) {
    if (!f) { f = SD.open(s_alertPath, FILE_APPEND); if (!f) { noteResult(false); return; } }
    timeCols(f, now); deviceCols(f, d, now);
    s_rows++;
  }
  if (f) { f.close(); noteResult(true); }
}
#endif  // ENABLE_SD_LOGGING

namespace SdLogger {

bool begin() {
#ifdef ENABLE_SD_LOGGING
  s_snap = static_cast<TrackedDevice*>(heap_caps_malloc(sizeof(TrackedDevice) * MAX_TRACKED_DEVICES,
                                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  SPI.begin(SD_SCK_PIN, SD_MISO_PIN, SD_MOSI_PIN, SD_CS_PIN);
  if (!s_snap || !SD.begin(SD_CS_PIN, SPI, 20000000)) {
    SD.end();
    SPI.end();
    Serial.println("[sd] no card — status LED enabled");
    return false;
  }

  Preferences p;
  if (p.begin("blefp", false)) {
    s_session = p.getUShort("sdsess", 0) + 1;
    p.putUShort("sdsess", s_session);
    p.end();
  }
  SD.mkdir(SD_LOG_DIR);
  snprintf(s_devPath,   sizeof(s_devPath),   SD_LOG_DIR "/s%04u_devices.csv", s_session);
  snprintf(s_alertPath, sizeof(s_alertPath), SD_LOG_DIR "/s%04u_alerts.csv",  s_session);
  s_active = writeHeader(s_devPath, DEV_HEADER) && writeHeader(s_alertPath, DEV_HEADER);
  Serial.printf("[sd] %s (%llu MB card) session %u -> %s\n", s_active ? "logging" : "header write FAILED",
                SD.cardSize() / (1024ULL * 1024ULL), s_session, s_devPath);
  s_lastSnap = millis();
  return s_active;
#else
  return false;
#endif
}

void update() {
#ifdef ENABLE_SD_LOGGING
  if (!s_active) return;
  uint32_t now = millis();
  writeAlerts(now);
  if (now - s_lastSnap >= SD_SNAPSHOT_MS) {
    s_lastSnap = now;
    writeSnapshot(now);
  }
#endif
}

#ifdef ENABLE_SD_LOGGING
bool     active()      { return s_active; }
uint16_t session()     { return s_session; }
uint32_t rowsWritten() { return s_rows; }
#else
bool     active()      { return false; }
uint16_t session()     { return 0; }
uint32_t rowsWritten() { return 0; }
#endif

void setWallClock(uint32_t epochS) {
  s_millisAtSet = millis();
  s_epochAtSet  = epochS;
}

uint32_t wallClock() {
  return s_epochAtSet ? s_epochAtSet + (millis() - s_millisAtSet) / 1000 : 0;
}

}  // namespace SdLogger
