#pragma once
// ---------------------------------------------------------------------------
// persistence.h — PSRAM device registry + rolling 5-minute bucket tracker +
// "Following You" alert engine.
//
// Concurrency: the registry is shared between the aggregator task (core 0)
// and the WebSocket broadcaster / WS command handler (core 1). Every access
// goes through lock()/unlock() (a FreeRTOS mutex). Never hold the lock across
// network I/O or SD writes.
// ---------------------------------------------------------------------------
#include <Arduino.h>
#include "config.h"
#include "fingerprinter.h"

struct TrackedDevice {
  uint64_t   key;              // 0 = empty slot
  uint32_t   first_seen_ms;
  uint32_t   last_seen_ms;
  uint32_t   sighting_count;
  uint32_t   bucket_epoch;     // absolute bucket index that bit 0 of bucket_flags refers to
  uint32_t   following_since_ms;
  float      rssi_ema;         // smoothed RSSI (multipath-resistant)
  int8_t     min_rssi, max_rssi, last_rssi;   // raw packet RSSI extremes
  int8_t     ema_min, ema_max;                // smoothed RSSI extremes (movement test)
  uint8_t    bucket_flags;     // bit i = seen in bucket (bucket_epoch - i); 6-bit window
  DeviceType type;
  uint8_t    flags;            // DF_* from fingerprinter.h
  uint8_t    findmy_status;
  uint16_t   company_id;
  uint8_t    mac[6];
  bool       user_ignored;
  bool       is_following;
  char       name[ADV_NAME_MAX];
  uint32_t   hist_min;                 // minute index (uptime) that hist[0] refers to
  int8_t     hist[HIST_MINUTES];       // hist[i] = strongest smoothed RSSI in minute (hist_min - i); 0 = not seen
};

struct TypeCounts {
  uint16_t airtag, findmy, smarttag, tile, meta_glasses, axon, flock, drone, randomized, total, tracked;
};

enum AlertConsumer : uint8_t { ALERT_SD = 0, ALERT_LORA, ALERT_SCREEN, ALERT_CONSUMERS };

namespace Persistence {
  bool begin();                                  // allocate registry in PSRAM, mutex, NVS ignore list

  bool lock(TickType_t wait = portMAX_DELAY);
  void unlock();

  // --- Called with the lock held ---------------------------------------------
  void ingest(const DetectionEvent& ev);         // aggregator: one sighting
  void tick(uint32_t now_ms);                    // slide window, expire, re-evaluate alerts
  TrackedDevice* registry();                     // MAX_TRACKED_DEVICES slots (key==0 => empty)
  TrackedDevice* find(uint64_t key);
  TypeCounts counts(uint32_t now_ms);
  uint8_t bucketsSeen(const TrackedDevice& d, uint32_t now_ms);  // distinct buckets in window
  uint32_t currentBucket(uint32_t now_ms);
  // RSSI history aligned to now: out[0] = oldest minute .. out[HIST_MINUTES-1] = this minute; 0 = not seen.
  void history(const TrackedDevice& d, uint32_t now_ms, int8_t out[HIST_MINUTES]);

  // --- UI controls (take the lock internally) ---------------------------------
  void setIgnored(uint64_t key, bool ignored);   // persisted to NVS
  void clearIgnored();
  void setMovingMode(bool on);
  bool movingMode();
  void setLockKey(uint64_t key);                 // Geiger lock target, 0 = none
  uint64_t lockKey();
  uint16_t ignoredCount();

  // Newly raised alerts (takes the lock internally). Each consumer has its own
  // read position, so all of them see every alert.
  bool popNewAlert(TrackedDevice& out, AlertConsumer who = ALERT_SD);

  // Key <-> string helpers for JSON / WS commands.
  void keyToHex(uint64_t key, char out[17]);
  uint64_t hexToKey(const char* s);
  void displayId(const TrackedDevice& d, char out[20]);   // "AA:BB:.." or "FM-xxxxxxxx"
}
