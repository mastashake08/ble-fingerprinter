#pragma once
// ---------------------------------------------------------------------------
// remote_id.h — ASTM F3411 / FAA "Remote ID" decoder (Bluetooth 4 legacy).
//
// Drones broadcast one 25-byte Open Drone ID message per advertisement
// (service data UUID 0xFFFA), rotating through Basic ID, Location, System,
// Self-ID and Operator ID. This module merges those messages per drone,
// keyed by the same registry key as the TrackedDevice.
//
// Receive-only. Not covered: Bluetooth 5 Long Range (needs extended scanning)
// and Wi-Fi Remote ID (beacon / NaN), which many drones use instead of BLE.
//
// Concurrency: every function is called with the registry lock held
// (Persistence::lock()), so no extra locking is needed here.
// ---------------------------------------------------------------------------
#include <Arduino.h>
#include <ArduinoJson.h>
#include "fingerprinter.h"

struct DroneInfo {
  uint64_t key;                 // 0 = empty slot
  uint32_t last_ms;             // any Remote ID message
  uint32_t loc_ms;              // last Location message (0 = never)
  uint32_t sys_ms;              // last System message (0 = never)
  char     uas_id[21];          // serial number / registration (Basic ID)
  uint8_t  id_type;             // 1 serial, 2 CAA registration, 3 UTM UUID, 4 session ID
  uint8_t  ua_type;             // 2 = helicopter/multirotor, ...
  uint8_t  status;              // 0 undeclared, 1 ground, 2 airborne, 3 emergency, 4 RID failure
  int32_t  lat, lon;            // 1e-7 degrees, 0 = unknown
  float    alt_geo;             // m (WGS-84), NAN = unknown
  float    height;              // m above takeoff or ground, NAN = unknown
  uint8_t  height_ref;          // 0 = above takeoff, 1 = above ground
  float    speed;               // m/s horizontal, NAN = unknown
  float    vspeed;              // m/s vertical, NAN = unknown
  uint16_t track;               // degrees 0..359, 361 = unknown
  int32_t  op_lat, op_lon;      // operator / take-off location, 1e-7 deg, 0 = unknown
  float    op_alt;              // m, NAN = unknown
  char     operator_id[21];
  char     self_id[24];         // free-text flight description
};

namespace RemoteId {
  bool begin();                                     // allocate the table in PSRAM
  void ingest(const DetectionEvent& ev);            // ev.flags & DF_RID_MSG
  void expire(uint32_t now_ms);                     // drop drones gone > DEVICE_EXPIRE_MS
  const DroneInfo* find(uint64_t key);
  void toJson(JsonObject o, const DroneInfo& d, uint32_t now_ms);
  size_t snapshot(DroneInfo* out, size_t max);      // copy of active drones (for the SD logger)
  uint16_t count();
}
