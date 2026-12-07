// ---------------------------------------------------------------------------
// ble_scanner.cpp — passive NimBLE scanner + raw AD structure hand-off.
//
// GUARDRAIL: receive-only. setActiveScan(false) means no SCAN_REQ is ever
// transmitted; the build disables the peripheral, central and broadcaster
// roles entirely (see platformio.ini), so this firmware cannot connect to,
// advertise as, or transmit at any BLE device.
// ---------------------------------------------------------------------------
#include "ble_scanner.h"
#include "config.h"
#include "fingerprinter.h"
#include <NimBLEDevice.h>

static QueueHandle_t     s_queue = nullptr;
static volatile uint32_t s_seen = 0, s_dropped = 0, s_parseErr = 0;

class PassiveScanCallbacks : public NimBLEScanCallbacks {
  void onResult(const NimBLEAdvertisedDevice* adv) override {
    s_seen++;

    DetectionEvent ev;
    memset(&ev, 0, sizeof(ev));
    ev.ts_ms = millis();
    ev.rssi  = adv->getRSSI();

    // ble_addr_t stores the address little-endian; flip to display order.
    const NimBLEAddress& addr = adv->getAddress();
    const uint8_t* v = addr.getVal();
    for (int i = 0; i < 6; ++i) ev.mac[i] = v[5 - i];

    // Random address type (RPA / NRPA / random static) or LAA bit => randomized.
    if (addr.getType() != BLE_ADDR_PUBLIC || (ev.mac[0] & 0x02)) ev.flags |= DF_RANDOM_ADDR;

    const std::vector<uint8_t>& payload = adv->getPayload();
    AdvFields fields;
    if (!Fingerprinter::parseAdStructures(payload.data(), payload.size(), fields)) s_parseErr++;
    Fingerprinter::classify(fields, ev);

    // Non-blocking: never stall the NimBLE host task.
    if (xQueueSend(s_queue, &ev, 0) != pdTRUE) s_dropped++;
  }

  void onScanEnd(const NimBLEScanResults&, int reason) override {
    // Continuous scans should not end; if the controller stops us (e.g. a
    // coexistence hiccup) resume immediately.
    NimBLEDevice::getScan()->start(0, false, true);
  }
};

static PassiveScanCallbacks s_callbacks;

namespace BleScanner {

bool begin(QueueHandle_t eventQueue) {
  s_queue = eventQueue;
  NimBLEDevice::init("");

  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->setScanCallbacks(&s_callbacks, /*wantDuplicates=*/true);  // need every packet for RSSI tracking
  scan->setActiveScan(false);                                     // PASSIVE: no scan requests transmitted
  scan->setInterval(SCAN_INTERVAL_MS);
  scan->setWindow(SCAN_WINDOW_MS);
  scan->setDuplicateFilter(0);
  scan->setMaxResults(0);                                         // don't cache results; we keep our own registry
  return scan->start(0 /*forever*/, false, true);
}

void setDuty(uint16_t intervalMs, uint16_t windowMs) {
  NimBLEScan* scan = NimBLEDevice::getScan();
  scan->setInterval(intervalMs);
  scan->setWindow(windowMs);
  scan->start(0, true, true);   // restart so the controller picks up the new timing
}

uint32_t advertisementsSeen() { return s_seen; }
uint32_t eventsDropped()      { return s_dropped; }
uint32_t parseErrors()        { return s_parseErr; }

}  // namespace BleScanner
