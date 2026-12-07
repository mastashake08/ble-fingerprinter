// ---------------------------------------------------------------------------
// main.cpp — XIAO ESP32-S3 BLE OUI & Payload Fingerprinter
//
// Task layout
//   Core 0: NimBLE host task (passive scan callback -> DetectionEvent queue)
//           aggregator task  (queue -> PSRAM registry, 1 Hz bucket/alert tick)
//   Core 1: broadcaster task (WS commands, 1 Hz state frame, 4 Hz lock frame)
//           AsyncTCP task, Arduino loop() (captive DNS, LED, optional SD log)
//
// RX-only: this firmware never connects to, advertises as, or transmits to
// any BLE device. The only transmitter in use is the Wi-Fi SoftAP.
// ---------------------------------------------------------------------------
#include <Arduino.h>
#include <WiFi.h>
#include <DNSServer.h>
#include "config.h"
#include "fingerprinter.h"
#include "ble_scanner.h"
#include "persistence.h"
#include "web_server.h"
#include "battery.h"

#ifdef ENABLE_SD_LOGGING
  #include <SPI.h>
  #include <SD.h>
  static bool s_sdReady = false;
#endif

static QueueHandle_t s_eventQueue = nullptr;
static DNSServer     s_dns;

// ---------------------------------------------------------------------------
// Core 0: drain DetectionEvents into the registry.
// ---------------------------------------------------------------------------
static void aggregatorTask(void*) {
  DetectionEvent ev;
  uint32_t lastTick = 0;
  for (;;) {
    if (xQueueReceive(s_eventQueue, &ev, pdMS_TO_TICKS(200)) == pdTRUE) {
      Persistence::lock();
      Persistence::ingest(ev);
      // Batch whatever else is waiting under the same lock (bounded).
      for (int i = 0; i < 32 && xQueueReceive(s_eventQueue, &ev, 0) == pdTRUE; ++i)
        Persistence::ingest(ev);
      Persistence::unlock();
    }
    uint32_t now = millis();
    if (now - lastTick >= 1000) {
      lastTick = now;
      Persistence::lock();
      Persistence::tick(now);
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
static void startSoftAp() {
  IPAddress ip(AP_IP_OCTETS);
  WiFi.mode(WIFI_AP);
  WiFi.softAPConfig(ip, ip, IPAddress(255, 255, 255, 0));
  const char* pass = strlen(AP_PASSWORD) >= 8 ? AP_PASSWORD : nullptr;
  WiFi.softAP(AP_SSID, pass, AP_CHANNEL, 0, AP_MAX_CLIENTS);
  s_dns.setErrorReplyCode(DNSReplyCode::NoError);
  s_dns.start(DNS_PORT, "*", ip);   // captive portal: every hostname -> 192.168.4.1
  Serial.printf("[ap] SSID '%s' at %s (%s)\n", AP_SSID, ip.toString().c_str(),
                pass ? "WPA2" : "open");
}

#ifdef ENABLE_SD_LOGGING
static void sdBegin() {
  SPI.begin(SD_SCK_PIN, SD_MISO_PIN, SD_MOSI_PIN, SD_CS_PIN);
  s_sdReady = SD.begin(SD_CS_PIN);
  if (s_sdReady && !SD.exists(SD_LOG_PATH)) {
    File f = SD.open(SD_LOG_PATH, FILE_WRITE);
    if (f) { f.println("uptime_ms,id,type,vendor,rssi,min_rssi,max_rssi,buckets,duration_m,sightings"); f.close(); }
  }
  Serial.printf("[sd] %s\n", s_sdReady ? "logging to " SD_LOG_PATH : "init failed");
}

static void sdLogAlerts() {
  if (!s_sdReady) return;
  TrackedDevice d;
  while (Persistence::popNewAlert(d)) {      // copies out; SD I/O happens unlocked
    char id[20];
    Persistence::displayId(d, id);
    DetectionEvent ev{};
    memcpy(ev.mac, d.mac, 6); ev.type = d.type; ev.flags = d.flags; ev.company_id = d.company_id;
    File f = SD.open(SD_LOG_PATH, FILE_APPEND);
    if (!f) return;
    f.printf("%lu,%s,%s,%s,%d,%d,%d,%u,%lu,%lu\n", (unsigned long)millis(), id,
             Fingerprinter::typeName(d.type), Fingerprinter::vendorFor(ev), d.last_rssi,
             d.min_rssi, d.max_rssi, __builtin_popcount(d.bucket_flags),
             (unsigned long)((d.last_seen_ms - d.first_seen_ms) / 60000),
             (unsigned long)d.sighting_count);
    f.close();
  }
}
#else
// Status LED (active LOW): slow heartbeat normally, fast blink while any
// FOLLOWING_ALERT is active.
static void updateLed() {
  uint32_t now = millis();
  bool on = WebUi::alertCount() ? ((now / 125) % 2 == 0)
                                : ((now % 2000) < 40);
  digitalWrite(LED_PIN, on ? LOW : HIGH);
}
#endif

// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 1500) { /* wait briefly for USB CDC */ }

  Serial.println("\n[boot] BLE Fingerprinter (passive / RX-only)");
  Serial.printf("[boot] PSRAM %s, %u bytes free\n", psramFound() ? "found" : "MISSING",
                (unsigned)ESP.getFreePsram());

#ifdef ENABLE_SD_LOGGING
  sdBegin();
#else
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, HIGH);   // off
#endif

  Battery::begin();
  Fingerprinter::begin();
  if (!Persistence::begin()) {
    Serial.println("[boot] FATAL: registry allocation failed");
  }

  s_eventQueue = xQueueCreate(DETECTION_QUEUE_LEN, sizeof(DetectionEvent));

  startSoftAp();
  WebUi::begin();

  xTaskCreatePinnedToCore(aggregatorTask,  "aggregator",  AGGREGATOR_STACK, nullptr, 3, nullptr, CORE_BLE);
  xTaskCreatePinnedToCore(broadcasterTask, "broadcaster", BROADCAST_STACK,  nullptr, 2, nullptr, CORE_NET);

  if (!BleScanner::begin(s_eventQueue)) Serial.println("[ble] scan start FAILED");
  else Serial.printf("[ble] passive scan %u/%u ms\n", SCAN_WINDOW_MS, SCAN_INTERVAL_MS);
}

void loop() {
  s_dns.processNextRequest();
  Battery::update();
#ifdef ENABLE_SD_LOGGING
  sdLogAlerts();
#else
  updateLed();
#endif

  static uint32_t lastLog = 0;
  if (millis() - lastLog >= 10000) {
    lastLog = millis();
    Serial.printf("[stat] adv=%lu drop=%lu perr=%lu alerts=%u ws=%u heap=%u psram=%u batt=%umV\n",
                  (unsigned long)BleScanner::advertisementsSeen(),
                  (unsigned long)BleScanner::eventsDropped(),
                  (unsigned long)BleScanner::parseErrors(),
                  WebUi::alertCount(), WebUi::clientCount(),
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram(),
                  (unsigned)Battery::millivolts());
  }
  vTaskDelay(pdMS_TO_TICKS(5));   // yield; loop() is not a callback/handler
}
