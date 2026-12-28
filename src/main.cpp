// ---------------------------------------------------------------------------
// main.cpp — BLE OUI & Payload Fingerprinter (XIAO ESP32-S3 / Heltec V4 / T-Watch S3)
//
// Task layout
//   Core 0: NimBLE host task (passive scan callback -> DetectionEvent queue)
//           aggregator task  (queue -> PSRAM registry, 1 Hz bucket/alert tick)
//   Core 1: broadcaster task (WS commands, 1 Hz state frame, 4 Hz lock frame)
//           AsyncTCP task, Arduino loop() (captive DNS, power, LED / SD log)
//           rns task         (LoRa boards: SX1262 + Reticulum / LXMF node)
//           ui task          (watch: LVGL touchscreen)
//
// BLE is RX-only: this firmware never connects to, advertises as, or transmits
// to any BLE device. Transmitters in use: the Wi-Fi SoftAP, and on LoRa boards
// the LoRa radio (Reticulum announces and LXMF replies/notifications).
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
#if HAS_LORA
#include "rns_node.h"
#endif
#if HAS_TOUCH_UI
#include "watch_ui.h"
#endif
#if HAS_OLED
#include "oled_status.h"
#endif
#if defined(BOARD_TWATCH_S3)
#include "board_twatch_s3.h"
#endif

static bool s_ledEnabled = false;  // XIAO: GPIO21 drives the LED only while no SD card is mounted on it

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
// Status LED: slow heartbeat normally, fast blink while any FOLLOWING_ALERT is
// active. On the XIAO Sense it is disabled while an SD card owns GPIO21.
static inline void ledWrite(bool on) {
#if BOARD_HAS_LED
  digitalWrite(LED_PIN, (on ^ (bool)LED_ACTIVE_LOW) ? HIGH : LOW);
#endif
}

static void updateLed() {
#if BOARD_HAS_LED
  bool want = !(SD_SHARES_LED_PIN && SdLogger::mounted());
  if (want != s_ledEnabled) {          // card mounted/unmounted: hand the pin over
    s_ledEnabled = want;
    if (want) { pinMode(LED_PIN, OUTPUT); ledWrite(false); }
  }
  if (!s_ledEnabled) return;
  if (Power::stealth()) { ledWrite(false); return; }   // stealth mode: LED dark
  uint32_t now = millis();
  bool on = WebUi::alertCount() ? ((now / 125) % 2 == 0)
                                : ((now % 2000) < 40);
  ledWrite(on);
#endif
}

// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 1500) { /* wait briefly for USB CDC */ }

  Serial.println("\n[boot] BLE Fingerprinter on " BOARD_LABEL " (BLE passive / RX-only)");
#if defined(BOARD_TWATCH_S3)
  TWatch::begin();     // PMU rails (LoRa, display, touch) must be up before anything uses them
#endif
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

#if HAS_LORA
  RnsNode::begin();    // own task: SX1262 + Reticulum + LXMF
#endif
#if HAS_OLED
  OledStatus::begin(); // own task: 128x64 status screen, PRG cycles pages
#endif
#if HAS_TOUCH_UI
  WatchUi::begin();    // own task: LovyanGFX touchscreen UI
#endif
}

// Serial console (non-blocking): "eco on|off", "hidden on|off". Handy for
// bench testing without joining the AP.
// Loop task only (the SD bus and GPIO21 are owned here).
static void retrySd() {
  if (SdLogger::active()) { Serial.println("[sd] already logging"); return; }
#if SD_SHARES_LED_PIN
  if (s_ledEnabled) { ledWrite(false); s_ledEnabled = false; }   // LED off; GPIO21 -> SD CS
#endif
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
#if BOARD_HAS_LED
    else if (!strncmp(buf, "stealth", 7)) Power::requestStealth(on);
#endif
    else if (!strncmp(buf, "hidden", 6)) Power::requestHidden(on);
    else if (!strcmp(buf, "sd"))         retrySd();
    else if (!strncmp(buf, "ssid ", 5))  Power::requestWifi(buf + 5, nullptr);
    else if (!strncmp(buf, "pass", 4))   Power::requestWifi(nullptr, buf[4] == ' ' ? buf + 5 : "");
    else if (!strcmp(buf, "wifi reset")) Power::requestWifiReset();
#if HAS_LORA
    else if (RnsNode::serialCommand(buf)) {}
#endif
#if HAS_TOUCH_UI
    else if (WatchUi::serialCommand(buf)) {}
#endif
    else Serial.println("[cmd] eco on|off, hidden on|off,"
#if BOARD_HAS_LED
                        " stealth on|off,"
#endif
                        " sd, ssid <name>, pass [<password>], wifi reset"
#if HAS_LORA
                        ", rns (status), rns announce, rns op add|del <hash>"
#endif
#if HAS_TOUCH_UI
                        ", touch flip, screen on"
#endif
                        );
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
