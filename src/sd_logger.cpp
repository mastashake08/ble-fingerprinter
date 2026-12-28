// ---------------------------------------------------------------------------
// sd_logger.cpp — see sd_logger.h.
// ---------------------------------------------------------------------------
#include "sd_logger.h"
#include "config.h"
#include "persistence.h"
#include "fingerprinter.h"
#include "remote_id.h"
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <math.h>

static volatile uint32_t s_epochAtSet = 0, s_millisAtSet = 0;
static volatile bool     s_retryRequested = false;

#ifdef ENABLE_SD_LOGGING
#include <SPI.h>
#include <SD.h>
#include "sd_diskio.h"
#include "ff.h"         // FatFs types for diskio.h
#include "diskio.h"     // disk_initialize(): talk to the card without mounting
#include <Preferences.h>

static volatile SdState s_state = SdState::NoCard;
static volatile bool    s_mounted = false;
static uint32_t         s_cardMb = 0;
static uint16_t         s_session = 0;
static uint32_t         s_rows = 0, s_lastSnap = 0;
static uint8_t          s_failures = 0;
static char             s_devPath[48], s_alertPath[48], s_dronePath[48];
static char             s_prefix[8];                  // "sNNNN_": current session's files
static TrackedDevice*   s_snap = nullptr;             // PSRAM copy of the registry slice to write
static DroneInfo        s_droneSnap[MAX_DRONES];

// The card's SPI bus. Boards with a LoRa radio on the default SPI bus give the
// card its own controller (SPI3 / HSPI) so the two never share a bus.
#if SD_OWN_SPI_BUS
static SPIClass         s_sdSpi(HSPI);
static SPIClass&        s_spi = s_sdSpi;
#else
static SPIClass&        s_spi = SPI;
#endif

// ---------------------------------------------------------------------------
// CSV helpers
// ---------------------------------------------------------------------------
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
  if (++s_failures >= 3 && s_state == SdState::Logging) {
    s_state = SdState::Error;
    Serial.println("[sd] write failed 3x — card removed, full or read-only? logging stopped "
                   "(Retry SD in the dashboard, or 'sd' on serial)");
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

static void optFloat(File& f, float v, int decimals) {
  if (isnan(v)) f.write(','); else f.printf("%.*f,", decimals, v);
}

static void droneCols(File& f, const DroneInfo& d) {
  uint64_t k = d.key;
  f.printf("%02X:%02X:%02X:%02X:%02X:%02X,",
           (unsigned)(k >> 40) & 0xFF, (unsigned)(k >> 32) & 0xFF, (unsigned)(k >> 24) & 0xFF,
           (unsigned)(k >> 16) & 0xFF, (unsigned)(k >> 8) & 0xFF, (unsigned)k & 0xFF);
  csvText(f, d.uas_id); f.write(',');
  f.printf("%u,", d.status);
  if (d.lat || d.lon) f.printf("%.7f,%.7f,", d.lat / 1e7, d.lon / 1e7); else f.print(",,");
  optFloat(f, d.alt_geo, 1);
  optFloat(f, d.height, 1);
  optFloat(f, d.speed, 2);
  if (d.track < 360) f.printf("%u,", d.track); else f.write(',');
  if (d.op_lat || d.op_lon) f.printf("%.7f,%.7f,", d.op_lat / 1e7, d.op_lon / 1e7); else f.print(",,");
  csvText(f, d.operator_id); f.write(',');
  csvText(f, d.self_id);
  f.write('\n');
}

static constexpr const char* DEV_HEADER =
  "uptime_s,epoch_s,id,type,vendor,name,rssi,rssi_avg,min_rssi,max_rssi,buckets,duration_m,sightings,random,following,ignored";
static constexpr const char* DRONE_HEADER =
  "uptime_s,epoch_s,id,uas_id,status,lat,lon,alt_m,height_m,speed_ms,track_deg,op_lat,op_lon,operator_id,description";

static void writeSnapshot(uint32_t now) {
  // Copy devices seen since the last snapshot (and active drones), then write without the lock.
  size_t n = 0, nd = 0;
  if (!Persistence::lock(pdMS_TO_TICKS(200))) return;
  TrackedDevice* reg = Persistence::registry();
  for (size_t i = 0; i < MAX_TRACKED_DEVICES; ++i)
    if (reg[i].key && now - reg[i].last_seen_ms <= SD_SNAPSHOT_MS) s_snap[n++] = reg[i];
  nd = RemoteId::snapshot(s_droneSnap, MAX_DRONES);
  Persistence::unlock();

  if (n) {
    File f = SD.open(s_devPath, FILE_APPEND);
    if (!f) { noteResult(false); return; }
    for (size_t i = 0; i < n; ++i) { timeCols(f, now); deviceCols(f, s_snap[i], now); }
    f.close();
    s_rows += n;
    noteResult(true);
  }

  size_t fresh = 0;
  for (size_t i = 0; i < nd; ++i) if (now - s_droneSnap[i].last_ms <= SD_SNAPSHOT_MS) s_droneSnap[fresh++] = s_droneSnap[i];
  if (fresh) {
    if (!SD.exists(s_dronePath) && !writeHeader(s_dronePath, DRONE_HEADER)) { noteResult(false); return; }
    File f = SD.open(s_dronePath, FILE_APPEND);
    if (!f) { noteResult(false); return; }
    for (size_t i = 0; i < fresh; ++i) { timeCols(f, now); droneCols(f, s_droneSnap[i]); }
    f.close();
    s_rows += fresh;
    noteResult(true);
  }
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

// ---------------------------------------------------------------------------
// Bus / mount helpers (loop task only)
// ---------------------------------------------------------------------------
static void releaseBus() {
  SD.end();
  s_spi.end();
  s_mounted = false;
}

// Mount with CS held high first, at conservative clock rates. Many cards (and
// the Sense board's long traces) fail at 20 MHz during init; 4 MHz is the
// Seeed reference rate, 1 MHz is the last resort.
static bool mountCard() {
  static const uint32_t kFreqs[] = { 4000000, 1000000 };
  for (uint32_t hz : kFreqs) {
    for (int attempt = 0; attempt < 2; ++attempt) {
      pinMode(SD_CS_PIN, OUTPUT);
      digitalWrite(SD_CS_PIN, HIGH);
      s_spi.begin(SD_SCK_PIN, SD_MISO_PIN, SD_MOSI_PIN, SD_CS_PIN);
      delay(10);   // boot/retry path on the loop task only (never a callback): let the card power up
      if (SD.begin(SD_CS_PIN, s_spi, hz) && SD.cardType() != CARD_NONE) {
        static const char* kTypes[] = { "none", "MMC", "SDSC", "SDHC/SDXC" };
        uint8_t t = SD.cardType();
        s_mounted = true;
        Serial.printf("[sd] mounted %s at %lu kHz\n", t <= CARD_SDHC ? kTypes[t] : "unknown",
                      (unsigned long)(hz / 1000));
        return true;
      }
      releaseBus();
    }
  }
  return false;
}

// After a failed mount: does a card answer at all? If it does, the failure is
// the filesystem (exFAT/NTFS/APFS/unformatted), not wiring or seating.
// Returns the card size in MB, or 0 if no card responded.
static uint32_t probeCardMb() {
  pinMode(SD_CS_PIN, OUTPUT);
  digitalWrite(SD_CS_PIN, HIGH);
  s_spi.begin(SD_SCK_PIN, SD_MISO_PIN, SD_MOSI_PIN, SD_CS_PIN);
  uint64_t mb = 0;
  uint8_t pdrv = sdcard_init(SD_CS_PIN, &s_spi, 1000000);
  if (pdrv != 0xFF) {
    if (disk_initialize(pdrv) == 0 && sdcard_type(pdrv) != CARD_NONE)
      mb = (uint64_t)sdcard_num_sectors(pdrv) * sdcard_sector_size(pdrv) / (1024ULL * 1024ULL);
    sdcard_uninit(pdrv);
  }
  s_spi.end();
  return (uint32_t)mb;
}

// Log file names are flat "sNNNN_xxx.csv": no paths, no dot-dot.
static bool validName(const char* n) {
  size_t len = n ? strlen(n) : 0;
  if (len < 5 || len > 40 || strcmp(n + len - 4, ".csv") != 0) return false;
  for (size_t i = 0; i < len; ++i) {
    char c = n[i];
    if (!isalnum((unsigned char)c) && c != '_' && c != '-' && !(c == '.' && i == len - 4)) return false;
  }
  return true;
}
#endif  // ENABLE_SD_LOGGING

// ===========================================================================
namespace SdLogger {

bool begin() {
#ifdef ENABLE_SD_LOGGING
  if (s_state == SdState::Logging) return true;
  if (s_mounted) releaseBus();   // retry after write errors: remount from scratch
  if (!s_snap)
    s_snap = static_cast<TrackedDevice*>(heap_caps_malloc(sizeof(TrackedDevice) * MAX_TRACKED_DEVICES,
                                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!s_snap) {
    Serial.println("[sd] snapshot buffer allocation failed (PSRAM?) — SD logging off");
    s_state = SdState::NoCard;
    return false;
  }
  if (!mountCard()) {
    if (uint32_t mb = probeCardMb()) {
      s_state = SdState::NotFat;
      s_cardMb = mb;
      Serial.printf("[sd] card found (%lu MB) but it is NOT FAT32 — likely exFAT%s. Reformat it as "
                    "FAT32 / MS-DOS (FAT) with a Master Boot Record (this erases the card), then "
                    "power-cycle or type 'sd'. Status LED enabled.\n",
                    (unsigned long)mb, mb > 32768 ? " (the factory format on cards over 32 GB)" : ", NTFS, APFS or unformatted");
      return false;
    }
    s_state = SdState::NoCard;
    s_cardMb = 0;
    Serial.println("[sd] no card found. Check: " SD_WIRING_HINT ", "
                   "card fully inserted, card formatted FAT32 (exFAT, the default on cards >32 GB, "
                   "is not supported). Type 'sd' on the serial console to retry.");
    return false;
  }
  s_failures = 0;
  s_cardMb = (uint32_t)(SD.cardSize() / (1024ULL * 1024ULL));

  // One session number per successful mount (a retried mount starts a new session).
  Preferences p;
  if (p.begin("blefp", false)) {
    s_session = p.getUShort("sdsess", 0) + 1;
    p.putUShort("sdsess", s_session);
    p.end();
  }
  SD.mkdir(SD_LOG_DIR);
  snprintf(s_prefix,    sizeof(s_prefix),    "s%04u_", s_session);
  snprintf(s_devPath,   sizeof(s_devPath),   SD_LOG_DIR "/%sdevices.csv", s_prefix);
  snprintf(s_alertPath, sizeof(s_alertPath), SD_LOG_DIR "/%salerts.csv",  s_prefix);
  snprintf(s_dronePath, sizeof(s_dronePath), SD_LOG_DIR "/%sdrones.csv",  s_prefix);
  bool ok = writeHeader(s_devPath, DEV_HEADER) && writeHeader(s_alertPath, DEV_HEADER);
  Serial.printf("[sd] %s (%lu MB card) session %u -> %s\n",
                ok ? "logging" : "header write FAILED (card read-only or full?)",
                (unsigned long)s_cardMb, s_session, s_devPath);
  if (!ok) {
    releaseBus();   // give GPIO21 back to the LED
    s_state = SdState::Error;
    return false;
  }
  s_state = SdState::Logging;
  s_lastSnap = millis();
  return true;
#else
  return false;
#endif
}

void update() {
#ifdef ENABLE_SD_LOGGING
  if (s_state != SdState::Logging) return;
  uint32_t now = millis();
  writeAlerts(now);
  if (now - s_lastSnap >= SD_SNAPSHOT_MS) {
    s_lastSnap = now;
    writeSnapshot(now);
  }
#endif
}

void requestRetry()     { s_retryRequested = true; }
bool takeRetryRequest() { bool r = s_retryRequested; s_retryRequested = false; return r; }

#ifdef ENABLE_SD_LOGGING
bool     active()      { return s_state == SdState::Logging; }
bool     mounted()     { return s_mounted; }
SdState  state()       { return s_state; }
uint32_t cardMb()      { return s_cardMb; }
uint16_t session()     { return s_session; }
uint32_t rowsWritten() { return s_rows; }
fs::FS*  filesystem()  { return active() ? &SD : nullptr; }

bool logPath(const char* name, char* out, size_t outSize) {
  if (!active() || !validName(name)) return false;
  snprintf(out, outSize, SD_LOG_DIR "/%s", name);
  return true;
}

size_t listLogs(JsonArray out) {
  if (!active()) return 0;
  File dir = SD.open(SD_LOG_DIR);
  if (!dir || !dir.isDirectory()) return 0;
  size_t n = 0;
  for (File f = dir.openNextFile(); f && n < SD_MAX_LIST_FILES; f = dir.openNextFile()) {
    const char* name = f.name();
    const char* base = strrchr(name, '/');
    base = base ? base + 1 : name;
    if (!f.isDirectory() && validName(base)) {
      JsonObject o = out.add<JsonObject>();
      o["n"] = base;   // copied: const char* from a temporary File is not kept
      o["s"] = (uint32_t)f.size();
      if (!strncmp(base, s_prefix, strlen(s_prefix))) o["cur"] = true;
      n++;
    }
    f.close();
  }
  dir.close();
  return n;
}

bool deleteLog(const char* name) {
  char path[64];
  if (!logPath(name, path, sizeof(path))) return false;
  if (!strncmp(name, s_prefix, strlen(s_prefix))) return false;   // never the live session
  return SD.remove(path);
}
#else
bool     active()      { return false; }
bool     mounted()     { return false; }
SdState  state()       { return SdState::Off; }
uint32_t cardMb()      { return 0; }
uint16_t session()     { return 0; }
uint32_t rowsWritten() { return 0; }
fs::FS*  filesystem()  { return nullptr; }
bool     logPath(const char*, char*, size_t) { return false; }
size_t   listLogs(JsonArray) { return 0; }
bool     deleteLog(const char*) { return false; }
#endif

const char* stateName() {
  switch (state()) {
    case SdState::Off:     return "off";
    case SdState::NoCard:  return "none";
    case SdState::NotFat:  return "notfat";
    case SdState::Logging: return "logging";
    case SdState::Error:   return "error";
  }
  return "none";
}

void setWallClock(uint32_t epochS) {
  s_millisAtSet = millis();
  s_epochAtSet  = epochS;
}

uint32_t wallClock() {
  return s_epochAtSet ? s_epochAtSet + (millis() - s_millisAtSet) / 1000 : 0;
}

}  // namespace SdLogger
