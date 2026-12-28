// ---------------------------------------------------------------------------
// main.cpp — XIAO ESP32-S3 BLE OUI & Payload Fingerprinter
//
// Task layout
//   Core 0: NimBLE host task (passive scan callback -> DetectionEvent queue)
//           aggregator task  (queue -> PSRAM registry, 1 Hz bucket/alert tick)
//   Core 1: broadcaster task (WS commands, 1 Hz state frame, 4 Hz lock frame)
//           AsyncTCP task, Arduino loop() (captive DNS, power, LED / SD log)
//
// RX-only: this firmware never connects to, advertises as, or transmits to
// any BLE device. The only transmitter in use is the Wi-Fi SoftAP.
// ---------------------------------------------------------------------------
#include <Arduino.h>
#include "config.h"
#include "fingerprinter.h"
#include "ble_scanner.h"
#include "persistence.h"
#include "web_server.h"
#include "battery.h"
#include "power.h"
#include "sd_logger.h"
#include "remote_id.h"

static bool s_ledEnabled = false;  // GPIO21 drives the LED only while no SD card is mounted on it

static QueueHandle_t s_eventQueue = nullptr;

// Registry lock held by the caller.
static inline void ingestEvent(const DetectionEvent& ev) {
  Persistence::ingest(ev);
  if (ev.flags & DF_RID_MSG) RemoteId::ingest(ev);
}

// ---------------------------------------------------------------------------
// Core 0: drain DetectionEvents into the registry.
// ---------------------------------------------------------------------------
static void aggregatorTask(void*) {
  DetectionEvent ev;
  uint32_t lastTick = 0;
  for (;;) {
    if (xQueueReceive(s_eventQueue, &ev, pdMS_TO_TICKS(200)) == pdTRUE) {
      Persistence::lock();
      ingestEvent(ev);
      // Batch whatever else is waiting under the same lock (bounded).
      for (int i = 0; i < 32 && xQueueReceive(s_eventQueue, &ev, 0) == pdTRUE; ++i)
        ingestEvent(ev);
      Persistence::unlock();
    }
    uint32_t now = millis();
    if (now - lastTick >= 1000) {
      lastTick = now;
      Persistence::lock();
      Persistence::tick(now);
      RemoteId::expire(now);
      Persistence::unlock();
    }
  }
}

// ---------------------------------------------------------------------------
// Core 1: WebSocket broadcaster. Fixed cadence, never per-packet.
// ---------------------------------------------------------------------------
static void broadcasterTask(void*) {
  TickType_t wake = xTaskGetTickCount();
  uint32_t lastState = 0, lastLock = 0;
  for (;;) {
    vTaskDelayUntil(&wake, pdMS_TO_TICKS(50));
    WebUi::processCommands();
    uint32_t now = millis();
    if (now - lastState >= WS_FRAME_PERIOD_MS) {
      lastState = now;
      WebUi::cleanup();
      WebUi::broadcastState();
    }
    if (now - lastLock >= WS_LOCK_PERIOD_MS) {
      lastLock = now;
      WebUi::broadcastLock();
    }
  }
}

// ---------------------------------------------------------------------------
// Status LED (active LOW): slow heartbeat normally, fast blink while any
// FOLLOWING_ALERT is active. Disabled when an SD card owns GPIO21.
static void updateLed() {
  bool want = !SdLogger::mounted();
  if (want != s_ledEnabled) {          // card mounted/unmounted: hand GPIO21 over
    s_ledEnabled = want;
    if (want) { pinMode(LED_PIN, OUTPUT); digitalWrite(LED_PIN, HIGH); }
  }
  if (!s_ledEnabled) return;
  uint32_t now = millis();
  bool on = WebUi::alertCount() ? ((now / 125) % 2 == 0)
                                : ((now % 2000) < 40);
  digitalWrite(LED_PIN, on ? LOW : HIGH);
}

// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 1500) { /* wait briefly for USB CDC */ }

  Serial.println("\n[boot] BLE Fingerprinter (passive / RX-only)");
  Serial.printf("[boot] PSRAM %s, %u bytes free\n", psramFound() ? "found" : "MISSING",
                (unsigned)ESP.getFreePsram());

  SdLogger::begin();   // card present -> GPIO21 is SD CS; updateLed() claims it otherwise

  Battery::begin();
  Fingerprinter::begin();
  if (!Persistence::begin()) {
    Serial.println("[boot] FATAL: registry allocation failed");
  }
  if (!RemoteId::begin()) Serial.println("[boot] Remote ID table allocation failed");

  s_eventQueue = xQueueCreate(DETECTION_QUEUE_LEN, sizeof(DetectionEvent));

  Power::begin();   // NVS settings, CPU profile, SoftAP + captive DNS (before the web server)
  WebUi::begin();

  xTaskCreatePinnedToCore(aggregatorTask,  "aggregator",  AGGREGATOR_STACK, nullptr, 3, nullptr, CORE_BLE);
  xTaskCreatePinnedToCore(broadcasterTask, "broadcaster", BROADCAST_STACK,  nullptr, 2, nullptr, CORE_NET);

  if (!BleScanner::begin(s_eventQueue)) Serial.println("[ble] scan start FAILED");
  else Serial.printf("[ble] passive scan %u/%u ms\n", SCAN_WINDOW_MS, SCAN_INTERVAL_MS);
}

// Serial console (non-blocking): "eco on|off", "hidden on|off". Handy for
// bench testing without joining the AP.
// Loop task only (the SD bus and GPIO21 are owned here).
static void retrySd() {
  if (SdLogger::active()) { Serial.println("[sd] already logging"); return; }
  if (s_ledEnabled) { digitalWrite(LED_PIN, HIGH); s_ledEnabled = false; }   // LED off; GPIO21 -> SD CS
  SdLogger::begin();
  updateLed();   // no card: GPIO21 back to the LED
}

static void serialCommands() {
  static char buf[80];
  static uint8_t n = 0;
  while (Serial.available()) {
    char c = Serial.read();
    if (c != '\n' && c != '\r') { if (n < sizeof(buf) - 1) buf[n++] = c; continue; }
    if (!n) continue;
    buf[n] = 0; n = 0;
    bool on = strstr(buf, " on") != nullptr;
    if      (!strncmp(buf, "eco", 3))    Power::requestEco(on);
    else if (!strncmp(buf, "hidden", 6)) Power::requestHidden(on);
    else if (!strcmp(buf, "sd"))         retrySd();
    else if (!strncmp(buf, "ssid ", 5))  Power::requestWifi(buf + 5, nullptr);
    else if (!strncmp(buf, "pass", 4))   Power::requestWifi(nullptr, buf[4] == ' ' ? buf + 5 : "");
    else if (!strcmp(buf, "wifi reset")) Power::requestWifiReset();
    else Serial.println("[cmd] eco on|off, hidden on|off, sd, ssid <name>, pass [<password>], wifi reset");
  }
}

void loop() {
  serialCommands();
  if (SdLogger::takeRetryRequest()) retrySd();   // dashboard "Retry SD"
  if (WebUi::rebootDue()) {                      // firmware update finished
    Serial.println("[ota] update complete — restarting");
    Serial.flush();
    ESP.restart();
  }
  Power::processDns();
  Power::update(WebUi::clientCount(), WebUi::alertCount());
  Battery::update();
  SdLogger::update();
  updateLed();

  static uint32_t lastLog = 0;
  if (millis() - lastLog >= 10000) {
    lastLog = millis();
    Serial.printf("[stat] adv=%lu drop=%lu perr=%lu alerts=%u ws=%u heap=%u psram=%u batt=%umV eco=%d ap=%d sd=%lu\n",
                  (unsigned long)BleScanner::advertisementsSeen(),
                  (unsigned long)BleScanner::eventsDropped(),
                  (unsigned long)BleScanner::parseErrors(),
                  WebUi::alertCount(), WebUi::clientCount(),
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram(),
                  (unsigned)Battery::millivolts(), Power::eco(), Power::apOn(),
                  (unsigned long)SdLogger::rowsWritten());
  }
  vTaskDelay(pdMS_TO_TICKS(5));   // yield; loop() is not a callback/handler
}
