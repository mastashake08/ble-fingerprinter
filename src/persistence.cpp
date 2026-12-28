// ---------------------------------------------------------------------------
// persistence.cpp — rolling time-bucket filter & FOLLOWING_ALERT engine.
//
// A device raises FOLLOWING_ALERT when ALL of:
//   1. seen in >= FOLLOW_MIN_BUCKETS distinct 5-min buckets of the last 30 min,
//      and its observed span (last_seen - first_seen) >= 15 min;
//   2. it is not stationary: smoothed RSSI spread > FOLLOW_RSSI_SPREAD_DB,
//      OR the user has enabled Moving Mode;
//   3. the user has not ignored / whitelisted it.
// ---------------------------------------------------------------------------
#include "persistence.h"
#include <Preferences.h>
#include <esp_heap_caps.h>
#include <freertos/semphr.h>

static TrackedDevice*    s_reg = nullptr;
static SemaphoreHandle_t s_mutex = nullptr;
static volatile bool     s_moving = false;
static volatile uint64_t s_lockKey = 0;

static uint64_t s_ignored[MAX_IGNORED_DEVICES];
static uint16_t s_ignoredCount = 0;

// Small ring of freshly raised alerts. Each consumer (SD logger, LoRa
// notifications, watch screen) keeps its own read position, so every one of
// them sees every alert; a slow consumer just loses the oldest entries.
static constexpr uint8_t ALERT_RING = 8;
static TrackedDevice s_alertRing[ALERT_RING];
static uint32_t s_alertSeq = 0;                       // alerts pushed so far
static uint32_t s_alertRead[ALERT_CONSUMERS] = {0};

static constexpr float RSSI_EMA_ALPHA = 0.2f;
static constexpr uint32_t EMA_WARMUP_SIGHTINGS = 5;
static constexpr uint8_t WINDOW_MASK = (1u << BUCKET_WINDOW) - 1;

// ---------------------------------------------------------------------------
static inline uint32_t bucketOf(uint32_t ms) { return ms / BUCKET_DURATION_MS; }

static inline uint32_t minuteOf(uint32_t ms) { return ms / 60000UL; }

// Shift the per-minute history so hist[0] is minute `cur`.
static void slideHistory(int8_t* hist, uint32_t& histMin, uint32_t cur) {
  if (cur == histMin) return;
  uint32_t delta = cur - histMin;
  if (delta >= HIST_MINUTES) memset(hist, 0, HIST_MINUTES);
  else { memmove(hist + delta, hist, HIST_MINUTES - delta); memset(hist, 0, delta); }
  histMin = cur;
}

static void slideWindow(TrackedDevice& d, uint32_t curBucket) {
  if (curBucket == d.bucket_epoch) return;
  uint32_t delta = curBucket - d.bucket_epoch;
  d.bucket_flags = (delta >= BUCKET_WINDOW) ? 0 : (uint8_t)((d.bucket_flags << delta) & WINDOW_MASK);
  d.bucket_epoch = curBucket;
}

// Specific signatures outrank generic/randomized/unknown classifications.
static uint8_t typeRank(DeviceType t) {
  switch (t) {
    case DEV_UNKNOWN:        return 0;
    case DEV_RANDOMIZED_BLE: return 1;
    case DEV_GENERIC_BLE:    return 2;
    default:                 return 3;
  }
}

static bool isIgnoredKey(uint64_t key) {
  for (uint16_t i = 0; i < s_ignoredCount; ++i) if (s_ignored[i] == key) return true;
  return false;
}

static void saveIgnored() {
  Preferences p;
  if (p.begin("blefp", false)) {
    p.putBytes("ignored", s_ignored, s_ignoredCount * sizeof(uint64_t));
    p.end();
  }
}

static void loadIgnored() {
  Preferences p;
  if (p.begin("blefp", true)) {
    size_t n = p.getBytesLength("ignored");
    if (n && n <= sizeof(s_ignored)) {
      p.getBytes("ignored", s_ignored, n);
      s_ignoredCount = n / sizeof(uint64_t);
    }
    p.end();
  }
}

static void pushAlert(const TrackedDevice& d) {
  s_alertRing[s_alertSeq % ALERT_RING] = d;
  s_alertSeq++;
}

static void evaluate(TrackedDevice& d, uint32_t now) {
  bool wasFollowing = d.is_following;
  uint8_t buckets = __builtin_popcount(d.bucket_flags & WINDOW_MASK);
  bool persistent = buckets >= FOLLOW_MIN_BUCKETS &&
                    (d.last_seen_ms - d.first_seen_ms) >= FOLLOW_MIN_SPAN_MS;
  bool moving = s_moving ||
                (d.sighting_count >= EMA_WARMUP_SIGHTINGS &&
                 (d.ema_max - d.ema_min) > FOLLOW_RSSI_SPREAD_DB);

  d.is_following = persistent && moving && !d.user_ignored;
  if (d.is_following && !wasFollowing) {
    d.following_since_ms = now;
    pushAlert(d);
  } else if (!d.is_following) {
    d.following_since_ms = 0;
  }
}

static TrackedDevice* allocSlot(uint32_t now) {
  TrackedDevice* victim = nullptr;
  for (size_t i = 0; i < MAX_TRACKED_DEVICES; ++i) {
    TrackedDevice& d = s_reg[i];
    if (d.key == 0) return &d;
    // Evict the stalest device that isn't an active alert.
    if (!d.is_following && (!victim || d.last_seen_ms < victim->last_seen_ms)) victim = &d;
  }
  return victim;  // may be nullptr only if every slot is an active alert
}

// ---------------------------------------------------------------------------
namespace Persistence {

bool begin() {
  s_mutex = xSemaphoreCreateMutex();
  size_t bytes = sizeof(TrackedDevice) * MAX_TRACKED_DEVICES;
  s_reg = static_cast<TrackedDevice*>(heap_caps_calloc(1, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!s_reg) {
    log_e("PSRAM registry allocation failed (%u bytes) - is PSRAM enabled?", (unsigned)bytes);
    return false;
  }
  loadIgnored();
  log_i("Registry: %u slots, %u bytes in PSRAM; %u ignored keys",
        MAX_TRACKED_DEVICES, (unsigned)bytes, s_ignoredCount);
  return s_mutex != nullptr;
}

bool lock(TickType_t wait) { return xSemaphoreTake(s_mutex, wait) == pdTRUE; }
void unlock()              { xSemaphoreGive(s_mutex); }

TrackedDevice* registry() { return s_reg; }

TrackedDevice* find(uint64_t key) {
  if (!key) return nullptr;
  for (size_t i = 0; i < MAX_TRACKED_DEVICES; ++i) if (s_reg[i].key == key) return &s_reg[i];
  return nullptr;
}

uint32_t currentBucket(uint32_t now) { return bucketOf(now); }

void history(const TrackedDevice& d, uint32_t now, int8_t out[HIST_MINUTES]) {
  int8_t h[HIST_MINUTES];
  memcpy(h, d.hist, HIST_MINUTES);
  uint32_t m = d.hist_min;
  slideHistory(h, m, minuteOf(now));
  for (size_t i = 0; i < HIST_MINUTES; ++i) out[i] = h[HIST_MINUTES - 1 - i];   // oldest first
}

uint8_t bucketsSeen(const TrackedDevice& d, uint32_t now) {
  TrackedDevice tmp = d;
  slideWindow(tmp, bucketOf(now));
  return __builtin_popcount(tmp.bucket_flags & WINDOW_MASK);
}

void ingest(const DetectionEvent& ev) {
  uint32_t now = ev.ts_ms;
  TrackedDevice* d = find(ev.key);
  if (!d) {
    d = allocSlot(now);
    if (!d) return;
    memset(d, 0, sizeof(*d));
    d->key = ev.key;
    d->first_seen_ms = now;
    d->bucket_epoch = bucketOf(now);
    d->min_rssi = d->max_rssi = ev.rssi;
    d->rssi_ema = ev.rssi;
    d->ema_min = d->ema_max = ev.rssi;
    d->company_id = 0xFFFF;
    d->user_ignored = isIgnoredKey(ev.key);
    d->hist_min = minuteOf(now);
  }

  slideWindow(*d, bucketOf(now));
  d->bucket_flags |= 0x01;
  d->last_seen_ms = now;
  d->sighting_count++;
  d->last_rssi = ev.rssi;
  if (ev.rssi < d->min_rssi) d->min_rssi = ev.rssi;
  if (ev.rssi > d->max_rssi) d->max_rssi = ev.rssi;

  d->rssi_ema += RSSI_EMA_ALPHA * (ev.rssi - d->rssi_ema);
  if (d->sighting_count >= EMA_WARMUP_SIGHTINGS) {
    int8_t e = (int8_t)lroundf(d->rssi_ema);
    if (d->sighting_count == EMA_WARMUP_SIGHTINGS) d->ema_min = d->ema_max = e;
    if (e < d->ema_min) d->ema_min = e;
    if (e > d->ema_max) d->ema_max = e;
  }

  slideHistory(d->hist, d->hist_min, minuteOf(now));
  int8_t he = (int8_t)lroundf(d->rssi_ema);
  if (he >= 0) he = -1;                               // 0 is reserved for "not seen"
  if (d->hist[0] == 0 || he > d->hist[0]) d->hist[0] = he;

  // Keep the most specific classification seen (e.g. a local name arriving later).
  if (typeRank(ev.type) >= typeRank(d->type)) d->type = ev.type;
  d->flags = (ev.flags & ~DF_RID_MSG) | (d->flags & DF_HAS_NAME);
  d->findmy_status = ev.findmy_status;
  if (ev.company_id != 0xFFFF) d->company_id = ev.company_id;
  memcpy(d->mac, ev.mac, 6);
  if (ev.name[0]) { strlcpy(d->name, ev.name, ADV_NAME_MAX); d->flags |= DF_HAS_NAME; }

  evaluate(*d, now);
}

void tick(uint32_t now) {
  uint32_t cur = bucketOf(now);
  for (size_t i = 0; i < MAX_TRACKED_DEVICES; ++i) {
    TrackedDevice& d = s_reg[i];
    if (!d.key) continue;
    if (now - d.last_seen_ms > DEVICE_EXPIRE_MS) { d.key = 0; continue; }
    slideWindow(d, cur);
    evaluate(d, now);
  }
}

TypeCounts counts(uint32_t now) {
  TypeCounts c{};
  for (size_t i = 0; i < MAX_TRACKED_DEVICES; ++i) {
    const TrackedDevice& d = s_reg[i];
    if (!d.key) continue;
    c.tracked++;
    if (now - d.last_seen_ms > ACTIVE_DEVICE_MS) continue;
    c.total++;
    switch (d.type) {
      case DEV_APPLE_AIRTAG:           c.airtag++; break;
      case DEV_APPLE_FINDMY_ACCESSORY: c.findmy++; break;
      case DEV_SAMSUNG_SMARTTAG:       c.smarttag++; break;
      case DEV_TILE_TRACKER:           c.tile++; break;
      case DEV_META_SMART_GLASSES:     c.meta_glasses++; break;
      case DEV_AXON_DEVICE:            c.axon++; break;
      case DEV_FLOCK_ALPR:             c.flock++; break;
      case DEV_DRONE_REMOTE_ID:        c.drone++; break;
      case DEV_RANDOMIZED_BLE:         c.randomized++; break;
      default: break;
    }
  }
  return c;
}

void setIgnored(uint64_t key, bool ignored) {
  if (!key) return;
  lock();
  bool listed = isIgnoredKey(key);
  if (ignored && !listed && s_ignoredCount < MAX_IGNORED_DEVICES) {
    s_ignored[s_ignoredCount++] = key;
  } else if (!ignored && listed) {
    for (uint16_t i = 0; i < s_ignoredCount; ++i)
      if (s_ignored[i] == key) { s_ignored[i] = s_ignored[--s_ignoredCount]; break; }
  }
  if (TrackedDevice* d = find(key)) { d->user_ignored = ignored; evaluate(*d, millis()); }
  unlock();
  saveIgnored();   // NVS write outside the lock
}

void clearIgnored() {
  lock();
  s_ignoredCount = 0;
  for (size_t i = 0; i < MAX_TRACKED_DEVICES; ++i) s_reg[i].user_ignored = false;
  unlock();
  saveIgnored();
}

uint16_t ignoredCount() { return s_ignoredCount; }

void setMovingMode(bool on) { s_moving = on; }
bool movingMode()           { return s_moving; }
void setLockKey(uint64_t k) { s_lockKey = k; }
uint64_t lockKey()          { return s_lockKey; }

bool popNewAlert(TrackedDevice& out, AlertConsumer who) {
  lock();
  uint32_t& rd = s_alertRead[who];
  if (s_alertSeq - rd > ALERT_RING) rd = s_alertSeq - ALERT_RING;   // fell behind: skip the overwritten ones
  bool ok = rd != s_alertSeq;
  if (ok) { out = s_alertRing[rd % ALERT_RING]; rd++; }
  unlock();
  return ok;
}

void keyToHex(uint64_t key, char out[17]) {
  snprintf(out, 17, "%08lx%08lx", (unsigned long)(key >> 32), (unsigned long)(key & 0xFFFFFFFF));
}

uint64_t hexToKey(const char* s) {
  return s ? strtoull(s, nullptr, 16) : 0;
}

void displayId(const TrackedDevice& d, char out[20]) {
  if (d.flags & DF_PAYLOAD_KEYED)
    snprintf(out, 20, "FM-%08lx", (unsigned long)(d.key & 0xFFFFFFFF));
  else
    snprintf(out, 20, "%02X:%02X:%02X:%02X:%02X:%02X",
             d.mac[0], d.mac[1], d.mac[2], d.mac[3], d.mac[4], d.mac[5]);
}

}  // namespace Persistence
