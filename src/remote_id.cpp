// ---------------------------------------------------------------------------
// remote_id.cpp — see remote_id.h. Field layout follows ASTM F3411-22a
// (Open Drone ID), all multi-byte fields little-endian.
// ---------------------------------------------------------------------------
#include "remote_id.h"
#include "config.h"
#include <esp_heap_caps.h>
#include <math.h>

enum : uint8_t {
  RID_BASIC_ID = 0x0, RID_LOCATION = 0x1, RID_AUTH = 0x2, RID_SELF_ID = 0x3,
  RID_SYSTEM = 0x4, RID_OPERATOR_ID = 0x5, RID_MESSAGE_PACK = 0xF,
};

static DroneInfo* s_drones = nullptr;

static inline uint16_t u16(const uint8_t* p) { return p[0] | (p[1] << 8); }
static inline int32_t  i32(const uint8_t* p) {
  return (int32_t)((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
}
// Altitude encoding: value * 0.5 - 1000 m; raw 0 means unknown.
static inline float altitude(const uint8_t* p) {
  uint16_t raw = u16(p);
  return raw ? raw * 0.5f - 1000.0f : NAN;
}
// Printable-ASCII copy of a fixed-width, NUL-padded text field.
static void text(char* out, size_t outSize, const uint8_t* p, size_t n) {
  size_t j = 0;
  for (size_t i = 0; i < n && j + 1 < outSize && p[i]; ++i)
    out[j++] = (p[i] >= 0x20 && p[i] < 0x7F && p[i] != '"' && p[i] != '\\') ? (char)p[i] : '?';
  while (j && out[j - 1] == ' ') --j;   // trim trailing spaces
  out[j] = 0;
}
static inline bool validCoord(int32_t lat, int32_t lon) {
  return (lat || lon) && lat >= -900000000 && lat <= 900000000 && lon >= -1800000000 && lon <= 1800000000;
}

static DroneInfo* slotFor(uint64_t key) {
  DroneInfo* empty = nullptr;
  DroneInfo* oldest = nullptr;
  for (size_t i = 0; i < MAX_DRONES; ++i) {
    DroneInfo& d = s_drones[i];
    if (d.key == key) return &d;
    if (!d.key) { if (!empty) empty = &d; continue; }
    if (!oldest || d.last_ms < oldest->last_ms) oldest = &d;
  }
  DroneInfo* d = empty ? empty : oldest;   // table full: reuse the stalest drone
  memset(d, 0, sizeof(*d));
  d->key = key;
  d->alt_geo = d->height = d->speed = d->vspeed = d->op_alt = NAN;
  d->track = 361;
  return d;
}

static void parseLocation(DroneInfo& d, const uint8_t* m, uint32_t now) {
  uint8_t flags = m[1];
  d.status     = flags >> 4;
  d.height_ref = (flags >> 2) & 1;
  uint16_t dir = m[2] + (((flags >> 1) & 1) ? 180 : 0);
  d.track      = dir < 360 ? dir : 361;
  uint8_t sp   = m[3];
  if (flags & 1) d.speed = (sp == 255) ? NAN : sp * 0.75f + 255 * 0.25f;
  else           d.speed = sp * 0.25f;
  int8_t vs    = (int8_t)m[4];
  d.vspeed     = (vs == 63) ? NAN : vs * 0.5f;   // 63 * 0.5 = 31.5 m/s = "unknown"
  int32_t lat = i32(m + 5), lon = i32(m + 9);
  if (validCoord(lat, lon)) { d.lat = lat; d.lon = lon; }
  d.alt_geo    = altitude(m + 15);
  d.height     = altitude(m + 17);
  d.loc_ms     = now;
}

static void parseSystem(DroneInfo& d, const uint8_t* m, uint32_t now) {
  int32_t lat = i32(m + 2), lon = i32(m + 6);
  if (validCoord(lat, lon)) { d.op_lat = lat; d.op_lon = lon; }
  d.op_alt = altitude(m + 18);
  d.sys_ms = now;
}

namespace RemoteId {

bool begin() {
  s_drones = static_cast<DroneInfo*>(heap_caps_calloc(MAX_DRONES, sizeof(DroneInfo),
                                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  return s_drones != nullptr;
}

void ingest(const DetectionEvent& ev) {
  if (!s_drones || !(ev.flags & DF_RID_MSG)) return;
  const uint8_t* m = ev.rid;
  uint8_t type = m[0] >> 4;
  if (type == RID_AUTH || type == RID_MESSAGE_PACK || type > RID_OPERATOR_ID) {
    // Nothing to show, but still refresh last-seen for a drone we already know.
    for (size_t i = 0; i < MAX_DRONES; ++i) if (s_drones[i].key == ev.key) s_drones[i].last_ms = ev.ts_ms;
    return;
  }
  DroneInfo& d = *slotFor(ev.key);
  d.last_ms = ev.ts_ms;
  switch (type) {
    case RID_BASIC_ID:
      d.id_type = m[1] >> 4;
      d.ua_type = m[1] & 0x0F;
      text(d.uas_id, sizeof(d.uas_id), m + 2, 20);
      break;
    case RID_LOCATION:    parseLocation(d, m, ev.ts_ms); break;
    case RID_SELF_ID:     text(d.self_id, sizeof(d.self_id), m + 2, 23); break;
    case RID_SYSTEM:      parseSystem(d, m, ev.ts_ms); break;
    case RID_OPERATOR_ID: text(d.operator_id, sizeof(d.operator_id), m + 2, 20); break;
  }
}

void expire(uint32_t now) {
  if (!s_drones) return;
  for (size_t i = 0; i < MAX_DRONES; ++i)
    if (s_drones[i].key && now - s_drones[i].last_ms > DEVICE_EXPIRE_MS) s_drones[i].key = 0;
}

const DroneInfo* find(uint64_t key) {
  if (!s_drones || !key) return nullptr;
  for (size_t i = 0; i < MAX_DRONES; ++i) if (s_drones[i].key == key) return &s_drones[i];
  return nullptr;
}

void toJson(JsonObject o, const DroneInfo& d, uint32_t now) {
  if (d.uas_id[0])      o["uas"] = d.uas_id;
  if (d.id_type)        o["idt"] = d.id_type;
  if (d.ua_type)        o["uat"] = d.ua_type;
  if (d.self_id[0])     o["desc"] = d.self_id;
  if (d.operator_id[0]) o["op_id"] = d.operator_id;
  if (d.loc_ms) {
    o["st"]    = d.status;
    o["loc_s"] = (now - d.loc_ms) / 1000;
    if (d.lat || d.lon) { o["lat"] = d.lat / 1e7; o["lon"] = d.lon / 1e7; }
    if (!isnan(d.alt_geo)) o["alt"] = roundf(d.alt_geo);
    if (!isnan(d.height))  { o["h"] = roundf(d.height); o["href"] = d.height_ref; }
    if (!isnan(d.speed))   o["spd"] = roundf(d.speed * 10) / 10;
    if (!isnan(d.vspeed))  o["vs"] = roundf(d.vspeed * 10) / 10;
    if (d.track < 360)     o["trk"] = d.track;
  }
  if (d.op_lat || d.op_lon) {
    o["op_lat"] = d.op_lat / 1e7;
    o["op_lon"] = d.op_lon / 1e7;
    if (!isnan(d.op_alt)) o["op_alt"] = roundf(d.op_alt);
  }
}

size_t snapshot(DroneInfo* out, size_t max) {
  size_t n = 0;
  if (!s_drones) return 0;
  for (size_t i = 0; i < MAX_DRONES && n < max; ++i) if (s_drones[i].key) out[n++] = s_drones[i];
  return n;
}

uint16_t count() {
  uint16_t n = 0;
  if (s_drones) for (size_t i = 0; i < MAX_DRONES; ++i) if (s_drones[i].key) n++;
  return n;
}

}  // namespace RemoteId
