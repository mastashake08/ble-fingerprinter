#pragma once
// ---------------------------------------------------------------------------
// fingerprinter.h — classifies a parsed BLE advertisement into a DeviceType
// using (in order of specificity) Manufacturer-Specific Data, 16-bit service
// UUIDs / service data, local-name signatures, and MAC OUI prefixes.
// ---------------------------------------------------------------------------
#include <Arduino.h>

enum DeviceType : uint8_t {
  DEV_UNKNOWN = 0,
  DEV_GENERIC_BLE,           // vendor known (company ID or OUI), no specific signature
  DEV_RANDOMIZED_BLE,        // locally administered / random address, nothing better known
  DEV_APPLE_AIRTAG,          // Find My (0x12), status device-type = AirTag
  DEV_APPLE_FINDMY_ACCESSORY,// Find My (0x12), third-party Find My tracker (Chipolo, etc.)
  DEV_APPLE_FINDMY_DEVICE,   // Find My (0x12) broadcast by an Apple device (lost/offline iPhone, Mac...)
  DEV_APPLE_AIRPODS,         // proximity pairing (0x07) or Find My status type = AirPods
  DEV_APPLE_NEARBY_INFO,     // nearby info (0x10): iPhone / iPad / Mac
  DEV_APPLE_OTHER,           // other Apple continuity frames
  DEV_SAMSUNG_SMARTTAG,
  DEV_TILE_TRACKER,
  DEV_META_SMART_GLASSES,
  DEV_AXON_DEVICE,
  DEV_FLOCK_ALPR,
  DEV_DRONE_REMOTE_ID,       // ASTM F3411 / FAA Remote ID broadcast (BLE service data 0xFFFA)
  DEV_TYPE_COUNT
};

// DetectionEvent.flags bits
enum : uint8_t {
  DF_RANDOM_ADDR      = 0x01,  // BLE random address type or LAA bit set
  DF_FINDMY_SEPARATED = 0x02,  // Find My full-key frame: tag is away from its owner
  DF_FINDMY_NEAR_OWNER= 0x04,  // Find My short frame: tag is near (registered to) its owner
  DF_HAS_NAME         = 0x08,
  DF_PAYLOAD_KEYED    = 0x10,  // registry key is a payload hash, not the MAC
  DF_RID_MSG          = 0x20,  // event only: ev.rid holds one 25-byte Remote ID message
};

static constexpr size_t RID_MSG_LEN = 25;

static constexpr size_t ADV_NAME_MAX = 24;

// Parsed result of one advertisement, passed from the NimBLE task to the
// aggregator over a FreeRTOS queue. POD only: copied by value.
struct DetectionEvent {
  uint64_t   key;            // registry key: MAC (48-bit) or (1<<63 | payload hash)
  uint32_t   ts_ms;
  uint8_t    mac[6];         // display order, mac[0] = most significant byte
  int8_t     rssi;
  DeviceType type;
  uint8_t    flags;
  uint8_t    findmy_status;  // raw Find My status byte (battery / device type), 0 if n/a
  uint16_t   company_id;     // 0xFFFF if no manufacturer data
  char       name[ADV_NAME_MAX]; // local name if advertised (passive scan: often empty)
  uint8_t    rid[RID_MSG_LEN];   // Remote ID message (valid when flags & DF_RID_MSG)
};

// Raw advertising payload fields extracted by the AD-structure parser.
struct AdvFields {
  const uint8_t* mfg      = nullptr;  // manufacturer data incl. 2-byte company ID
  uint8_t        mfg_len  = 0;
  uint16_t       uuid16[8];
  uint8_t        uuid16_count = 0;
  uint16_t       svc_data_uuid[4];
  uint8_t        svc_data_count = 0;
  char           name[ADV_NAME_MAX] = {0};
  const uint8_t* rid      = nullptr;  // Remote ID message (RID_MSG_LEN bytes) from service data 0xFFFA
};

namespace Fingerprinter {
  // Copies the OUI table into PSRAM and sorts it for binary search.
  void begin();

  // Walks [len][type][data...] AD structures. Returns false on malformed data.
  bool parseAdStructures(const uint8_t* data, size_t len, AdvFields& out);

  // Fills ev.type / ev.flags / ev.company_id / ev.key / ev.findmy_status.
  // ev.mac, ev.rssi, and random-address flag must already be set.
  void classify(const AdvFields& f, DetectionEvent& ev);

  const char* typeName(DeviceType t);        // "APPLE_AIRTAG", ...
  const char* shortLabel(DeviceType t);      // "AirTag", "Flock ALPR", ... (LoRa messages, watch screen)
  const char* vendorFor(const DetectionEvent& ev);   // human vendor string
  const char* companyName(uint16_t id);      // nullptr if unknown
  const char* ouiVendor(const uint8_t mac[6]);       // nullptr if unknown
  bool isTracker(DeviceType t);
  bool isSurveillance(DeviceType t);
  bool isDrone(DeviceType t);
}
