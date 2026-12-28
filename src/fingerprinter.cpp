// ---------------------------------------------------------------------------
// fingerprinter.cpp — AD-structure parser + vendor/device classifier.
//
// Everything here runs inside the NimBLE host task (core 0), so it must be
// fast, allocation-free, and never block.
// ---------------------------------------------------------------------------
#include "fingerprinter.h"
#include <esp_heap_caps.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>

// ===========================================================================
// Signature constants
// ===========================================================================
static constexpr uint16_t CID_APPLE          = 0x004C;
static constexpr uint16_t CID_SAMSUNG        = 0x0075;
static constexpr uint16_t CID_META           = 0x01AB;  // Meta Platforms, Inc.
static constexpr uint16_t CID_META_TECH      = 0x058E;  // Meta Platforms Technologies (Luxottica-built glasses)
static constexpr uint16_t CID_TILE           = 0x0642;

static constexpr uint16_t UUID_SMARTTAG      = 0xFD5A;  // Samsung SmartTag
static constexpr uint16_t UUID_TILE          = 0xFEED;  // Tile
static constexpr uint16_t UUID_TILE_ALT      = 0xFEEC;  // Tile (secondary)
static constexpr uint16_t UUID_REMOTE_ID     = 0xFFFA;  // ASTM F3411 Remote ID (ASTM International)
static constexpr uint8_t  RID_APP_CODE       = 0x0D;    // Open Drone ID application code

// Apple continuity / Find My TLV subtypes (inside 0x004C manufacturer data)
static constexpr uint8_t  APPLE_PROXIMITY_PAIRING = 0x07; // AirPods & Beats
static constexpr uint8_t  APPLE_NEARBY_INFO       = 0x10;
static constexpr uint8_t  APPLE_FINDMY            = 0x12;
static constexpr uint8_t  FINDMY_LEN_SEPARATED    = 0x19; // 25 bytes: status + 22 key bytes + key bits + hint
static constexpr uint8_t  FINDMY_LEN_NEAR_OWNER   = 0x02; // 2 bytes: status + hint

// Flock Safety: extend these with OUIs / 16-bit service UUIDs verified in your
// own field captures. Terminate with 0.
static const uint32_t FLOCK_OUIS[]          = { 0 };
static const uint16_t FLOCK_SERVICE_UUIDS[] = { 0 };

// Local-name prefixes. First list is case-insensitive, second case-sensitive.
static const char* const AXON_NAMES_CI[]  = { "axon", nullptr };
static const char* const AXON_NAMES_CS[]  = { "AB3", "AB4", "Fleet", nullptr };
// "Flock" covers "Flock-..." provisioning beacons. The others are
// community-reported names seen on Flock hardware; verify locally.
static const char* const FLOCK_NAMES_CI[] = { "flock", "fs ext battery", "penguin", "pigvision", nullptr };

// ===========================================================================
// OUI table (copied to PSRAM at boot, sorted, binary-searched)
// ===========================================================================
struct OuiEntry { uint32_t oui; const char* vendor; };

static const OuiEntry OUI_SEED[] = {
  // Axon / TASER International
  { 0x0025DF, "Axon (TASER Intl)" },
  // IEEE MA-S shared block that contains Axon assignments; low confidence on its own.
  { 0x0050C2, "IEEE MA-S block (possible Axon)" },
  // Espressif (common in IoT, provisioning beacons, many ALPR/camera boards)
  { 0x240AC4, "Espressif" }, { 0x246F28, "Espressif" }, { 0x30AEA4, "Espressif" },
  { 0x3C71BF, "Espressif" }, { 0x7C9EBD, "Espressif" }, { 0x84F3EB, "Espressif" },
  { 0xA4CF12, "Espressif" }, { 0xAC67B2, "Espressif" }, { 0xC44F33, "Espressif" },
  { 0xDC5475, "Espressif" }, { 0xE8DB84, "Espressif" }, { 0xF412FA, "Espressif" },
  { 0x348518, "Espressif" }, { 0x483FDA, "Espressif" },
  // Raspberry Pi
  { 0xB827EB, "Raspberry Pi" }, { 0xDCA632, "Raspberry Pi" }, { 0xE45F01, "Raspberry Pi" },
};
static constexpr size_t OUI_SEED_COUNT = sizeof(OUI_SEED) / sizeof(OUI_SEED[0]);

static OuiEntry* s_ouiTable = nullptr;   // PSRAM
static size_t    s_ouiCount = 0;

static int cmpOui(const void* a, const void* b) {
  uint32_t x = static_cast<const OuiEntry*>(a)->oui;
  uint32_t y = static_cast<const OuiEntry*>(b)->oui;
  return (x > y) - (x < y);
}

// ===========================================================================
// Bluetooth SIG company identifiers (flash-resident, small)
// ===========================================================================
struct CompanyEntry { uint16_t id; const char* name; };
static const CompanyEntry COMPANIES[] = {
  { 0x0002, "Intel" },       { 0x0006, "Microsoft" },   { 0x000D, "Texas Instruments" },
  { 0x000F, "Broadcom" },    { 0x001D, "Qualcomm" },    { 0x004C, "Apple" },
  { 0x0059, "Nordic Semi" }, { 0x0075, "Samsung" },     { 0x0087, "Garmin" },
  { 0x009E, "Bose" },        { 0x00E0, "Google" },      { 0x012D, "Sony" },
  { 0x0157, "Huami" },       { 0x0171, "Amazon" },      { 0x01AB, "Meta" },
  { 0x02E5, "Espressif" },   { 0x038F, "Xiaomi" },      { 0x0499, "Ruuvi" },
  { 0x058E, "Meta (Luxottica)" }, { 0x0642, "Tile" },
};

// ===========================================================================
// Helpers
// ===========================================================================
static inline uint32_t ouiOf(const uint8_t mac[6]) {
  return (uint32_t(mac[0]) << 16) | (uint32_t(mac[1]) << 8) | mac[2];
}

static inline uint64_t macKey(const uint8_t mac[6]) {
  uint64_t k = 0;
  for (int i = 0; i < 6; ++i) k = (k << 8) | mac[i];
  return k;
}

static uint64_t fnv1a64(const uint8_t* p, size_t n) {
  uint64_t h = 0xcbf29ce484222325ULL;
  for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 0x100000001b3ULL; }
  return h;
}

static bool nameMatches(const char* name, const char* const* ci, const char* const* cs) {
  if (!name || !name[0]) return false;
  if (ci) for (int i = 0; ci[i]; ++i) if (strncasecmp(name, ci[i], strlen(ci[i])) == 0) return true;
  if (cs) for (int i = 0; cs[i]; ++i) if (strncmp(name, cs[i], strlen(cs[i])) == 0) return true;
  return false;
}

static bool hasUuid(const AdvFields& f, uint16_t uuid) {
  if (!uuid) return false;
  for (uint8_t i = 0; i < f.uuid16_count; ++i)   if (f.uuid16[i] == uuid) return true;
  for (uint8_t i = 0; i < f.svc_data_count; ++i) if (f.svc_data_uuid[i] == uuid) return true;
  return false;
}

static bool isFlockOui(uint32_t oui) {
  for (int i = 0; FLOCK_OUIS[i]; ++i) if (FLOCK_OUIS[i] == oui) return true;
  return false;
}

static bool hasFlockUuid(const AdvFields& f) {
  for (int i = 0; FLOCK_SERVICE_UUIDS[i]; ++i) if (hasUuid(f, FLOCK_SERVICE_UUIDS[i])) return true;
  return false;
}

// Apple manufacturer data: [4C 00] then a sequence of [subtype][len][data...].
// Returns true and fills ev if a known subtype was found.
static bool classifyApple(const uint8_t* m, uint8_t len, DetectionEvent& ev) {
  DeviceType best = DEV_APPLE_OTHER;
  size_t i = 2;
  while (i + 2 <= len) {
    uint8_t sub = m[i], slen = m[i + 1];
    const uint8_t* d = m + i + 2;
    if (i + 2 + slen > len) break;  // truncated TLV

    if (sub == APPLE_FINDMY && slen >= 1) {
      uint8_t status = d[0];
      ev.findmy_status = status;
      switch ((status >> 4) & 0x03) {   // Find My status byte: bits 4-5 = device class
        case 1:  ev.type = DEV_APPLE_AIRTAG;           break;
        case 2:  ev.type = DEV_APPLE_FINDMY_ACCESSORY; break;
        case 3:  ev.type = DEV_APPLE_AIRPODS;          break;
        default: ev.type = DEV_APPLE_FINDMY_DEVICE;    break;
      }
      if (slen == FINDMY_LEN_SEPARATED) {
        // Separated from owner: advertises the full rotating public key.
        // Key the registry on that key so the fingerprint survives any MAC
        // churn that is not accompanied by a key rotation.
        ev.flags |= DF_FINDMY_SEPARATED | DF_PAYLOAD_KEYED;
        ev.key = (1ULL << 63) | (fnv1a64(d + 1, slen - 1) & 0x7FFFFFFFFFFFFFFFULL);
      } else if (slen == FINDMY_LEN_NEAR_OWNER) {
        ev.flags |= DF_FINDMY_NEAR_OWNER;
      }
      return true;                       // Find My is the most specific Apple frame
    }
    if (sub == APPLE_PROXIMITY_PAIRING) best = DEV_APPLE_AIRPODS;
    else if (sub == APPLE_NEARBY_INFO && best == DEV_APPLE_OTHER) best = DEV_APPLE_NEARBY_INFO;
    i += 2 + slen;
  }
  ev.type = best;
  return true;
}

// ===========================================================================
// Public API
// ===========================================================================
namespace Fingerprinter {

void begin() {
  s_ouiCount = OUI_SEED_COUNT;
  s_ouiTable = static_cast<OuiEntry*>(heap_caps_malloc(sizeof(OuiEntry) * s_ouiCount,
                                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (!s_ouiTable) {
    // No PSRAM: fall back to the internal heap rather than failing.
    s_ouiTable = static_cast<OuiEntry*>(malloc(sizeof(OuiEntry) * s_ouiCount));
  }
  memcpy(s_ouiTable, OUI_SEED, sizeof(OuiEntry) * s_ouiCount);
  qsort(s_ouiTable, s_ouiCount, sizeof(OuiEntry), cmpOui);
}

bool parseAdStructures(const uint8_t* data, size_t len, AdvFields& out) {
  size_t i = 0;
  while (i < len) {
    uint8_t adLen = data[i];
    if (adLen == 0) break;                         // early terminator / padding
    if (i + 1 + adLen > len) return false;         // malformed
    uint8_t type = data[i + 1];
    const uint8_t* p = data + i + 2;
    uint8_t plen = adLen - 1;

    switch (type) {
      case 0x02: case 0x03:                        // incomplete / complete 16-bit UUID list
        for (uint8_t j = 0; j + 1 < plen && out.uuid16_count < 8; j += 2)
          out.uuid16[out.uuid16_count++] = p[j] | (p[j + 1] << 8);
        break;
      case 0x08: case 0x09: {                      // shortened / complete local name
        size_t n = plen < ADV_NAME_MAX - 1 ? plen : ADV_NAME_MAX - 1;
        if (type == 0x09 || !out.name[0]) {        // prefer complete name
          for (size_t j = 0; j < n; ++j) {
            char c = (char)p[j];
            out.name[j] = (c >= 0x20 && c < 0x7F && c != '"' && c != '\\') ? c : '?';
          }
          out.name[n] = 0;
        }
        break;
      }
      case 0x16: {                                 // service data, 16-bit UUID
        if (plen < 2) break;
        uint16_t u = p[0] | (p[1] << 8);
        if (out.svc_data_count < 4) out.svc_data_uuid[out.svc_data_count++] = u;
        // Remote ID (BLE 4 legacy): [FA FF][0x0D app code][counter][25-byte message]
        if (u == UUID_REMOTE_ID && plen >= 4 + RID_MSG_LEN && p[2] == RID_APP_CODE && !out.rid)
          out.rid = p + 4;
        break;
      }
      case 0xFF:                                   // manufacturer specific data
        if (plen >= 2 && !out.mfg) { out.mfg = p; out.mfg_len = plen; }
        break;
      default: break;
    }
    i += 1 + adLen;
  }
  return true;
}

void classify(const AdvFields& f, DetectionEvent& ev) {
  ev.type = DEV_UNKNOWN;
  ev.findmy_status = 0;
  ev.company_id = f.mfg ? (uint16_t)(f.mfg[0] | (f.mfg[1] << 8)) : 0xFFFF;
  ev.key = macKey(ev.mac);
  strlcpy(ev.name, f.name, ADV_NAME_MAX);
  if (ev.name[0]) ev.flags |= DF_HAS_NAME;

  const uint32_t oui = ouiOf(ev.mac);
  const bool randomAddr = ev.flags & DF_RANDOM_ADDR;

  // 1. Manufacturer data / service UUID signatures (most specific)
  if (f.rid) {
    ev.type = DEV_DRONE_REMOTE_ID;
    memcpy(ev.rid, f.rid, RID_MSG_LEN);
    ev.flags |= DF_RID_MSG;
    return;
  }
  if (ev.company_id == CID_APPLE) { classifyApple(f.mfg, f.mfg_len, ev); return; }
  if (hasUuid(f, UUID_SMARTTAG))  { ev.type = DEV_SAMSUNG_SMARTTAG; return; }
  if (ev.company_id == CID_TILE || hasUuid(f, UUID_TILE) || hasUuid(f, UUID_TILE_ALT)) {
    ev.type = DEV_TILE_TRACKER; return;
  }
  if (ev.company_id == CID_META || ev.company_id == CID_META_TECH) {
    ev.type = DEV_META_SMART_GLASSES; return;
  }

  // 2. Surveillance signatures: OUI (only meaningful on public addresses) + local name
  if ((!randomAddr && (oui == 0x0025DF || oui == 0x0050C2)) ||
      nameMatches(ev.name, AXON_NAMES_CI, AXON_NAMES_CS)) {
    ev.type = DEV_AXON_DEVICE; return;
  }
  if (nameMatches(ev.name, FLOCK_NAMES_CI, nullptr) ||
      hasFlockUuid(f) ||
      (!randomAddr && isFlockOui(oui))) {
    ev.type = DEV_FLOCK_ALPR; return;
  }

  // 3. Generic
  if (ev.company_id != 0xFFFF && companyName(ev.company_id)) { ev.type = DEV_GENERIC_BLE; return; }
  if (randomAddr)                                           { ev.type = DEV_RANDOMIZED_BLE; return; }
  if (ouiVendor(ev.mac))                                    { ev.type = DEV_GENERIC_BLE; return; }
  ev.type = DEV_UNKNOWN;
}

const char* typeName(DeviceType t) {
  switch (t) {
    case DEV_GENERIC_BLE:            return "GENERIC_BLE";
    case DEV_RANDOMIZED_BLE:         return "RANDOMIZED_BLE";
    case DEV_APPLE_AIRTAG:           return "APPLE_AIRTAG";
    case DEV_APPLE_FINDMY_ACCESSORY: return "APPLE_FINDMY_ACCESSORY";
    case DEV_APPLE_FINDMY_DEVICE:    return "APPLE_FINDMY_DEVICE";
    case DEV_APPLE_AIRPODS:          return "APPLE_AIRPODS";
    case DEV_APPLE_NEARBY_INFO:      return "APPLE_NEARBY_INFO";
    case DEV_APPLE_OTHER:            return "APPLE_OTHER";
    case DEV_SAMSUNG_SMARTTAG:       return "SAMSUNG_SMARTTAG";
    case DEV_TILE_TRACKER:           return "TILE_TRACKER";
    case DEV_META_SMART_GLASSES:     return "META_SMART_GLASSES";
    case DEV_AXON_DEVICE:            return "AXON_DEVICE";
    case DEV_FLOCK_ALPR:             return "FLOCK_ALPR";
    case DEV_DRONE_REMOTE_ID:        return "DRONE_REMOTE_ID";
    default:                         return "UNKNOWN";
  }
}

const char* shortLabel(DeviceType t) {
  switch (t) {
    case DEV_APPLE_AIRTAG:           return "AirTag";
    case DEV_APPLE_FINDMY_ACCESSORY: return "Find My tracker";
    case DEV_APPLE_FINDMY_DEVICE:    return "Find My (Apple)";
    case DEV_APPLE_AIRPODS:          return "AirPods";
    case DEV_APPLE_NEARBY_INFO:      return "iPhone/iPad/Mac";
    case DEV_APPLE_OTHER:            return "Apple";
    case DEV_SAMSUNG_SMARTTAG:       return "SmartTag";
    case DEV_TILE_TRACKER:           return "Tile";
    case DEV_META_SMART_GLASSES:     return "Meta glasses";
    case DEV_AXON_DEVICE:            return "Axon";
    case DEV_FLOCK_ALPR:             return "Flock ALPR";
    case DEV_DRONE_REMOTE_ID:        return "Drone";
    case DEV_RANDOMIZED_BLE:         return "Randomized";
    case DEV_GENERIC_BLE:            return "BLE";
    default:                         return "Unknown";
  }
}

const char* companyName(uint16_t id) {
  for (const auto& c : COMPANIES) if (c.id == id) return c.name;
  return nullptr;
}

const char* ouiVendor(const uint8_t mac[6]) {
  if (!s_ouiTable) return nullptr;
  OuiEntry key{ ouiOf(mac), nullptr };
  auto* hit = static_cast<OuiEntry*>(bsearch(&key, s_ouiTable, s_ouiCount, sizeof(OuiEntry), cmpOui));
  return hit ? hit->vendor : nullptr;
}

const char* vendorFor(const DetectionEvent& ev) {
  switch (ev.type) {
    case DEV_APPLE_AIRTAG: case DEV_APPLE_FINDMY_DEVICE: case DEV_APPLE_AIRPODS:
    case DEV_APPLE_NEARBY_INFO: case DEV_APPLE_OTHER:
      return "Apple";
    case DEV_APPLE_FINDMY_ACCESSORY: return "Find My accessory";
    case DEV_SAMSUNG_SMARTTAG:       return "Samsung";
    case DEV_TILE_TRACKER:           return "Tile";
    case DEV_META_SMART_GLASSES:     return "Meta / Luxottica";
    case DEV_AXON_DEVICE:            return "Axon";
    case DEV_FLOCK_ALPR:             return "Flock Safety";
    case DEV_DRONE_REMOTE_ID:        return "Drone (Remote ID)";
    default: break;
  }
  if (ev.company_id != 0xFFFF) { const char* c = companyName(ev.company_id); if (c) return c; }
  if (!(ev.flags & DF_RANDOM_ADDR)) { const char* o = ouiVendor(ev.mac); if (o) return o; }
  return (ev.flags & DF_RANDOM_ADDR) ? "Randomized" : "Unknown";
}

bool isTracker(DeviceType t) {
  return t == DEV_APPLE_AIRTAG || t == DEV_APPLE_FINDMY_ACCESSORY ||
         t == DEV_SAMSUNG_SMARTTAG || t == DEV_TILE_TRACKER;
}

bool isSurveillance(DeviceType t) {
  return t == DEV_AXON_DEVICE || t == DEV_FLOCK_ALPR || t == DEV_META_SMART_GLASSES;
}

bool isDrone(DeviceType t) { return t == DEV_DRONE_REMOTE_ID; }

}  // namespace Fingerprinter
