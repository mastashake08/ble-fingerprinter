#pragma once
// ---------------------------------------------------------------------------
// ble_scanner.h — passive (RX-only) NimBLE observer. Each advertisement is
// parsed + classified inside the NimBLE host task and handed to the
// aggregator as a DetectionEvent over a FreeRTOS queue. Nothing in the scan
// callback blocks: if the queue is full the event is dropped and counted.
// ---------------------------------------------------------------------------
#include <Arduino.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>

namespace BleScanner {
  // Initializes NimBLE in observer-only mode and starts a continuous passive scan.
  bool begin(QueueHandle_t eventQueue);

  // Change scan interval/window (ms) on the fly. Call from one task only.
  void setDuty(uint16_t intervalMs, uint16_t windowMs);

  uint32_t advertisementsSeen();   // total callbacks
  uint32_t eventsDropped();        // queue-full drops
  uint32_t parseErrors();          // malformed AD structures
}
