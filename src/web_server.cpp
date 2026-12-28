// ---------------------------------------------------------------------------
// web_server.cpp — HTTP + captive portal + WebSocket state emitter.
// ---------------------------------------------------------------------------
#include "web_server.h"
#include "config.h"
#include "persistence.h"
#include "fingerprinter.h"
#include "ble_scanner.h"
#include "battery.h"
#include "power.h"
#include "sd_logger.h"
#include "remote_id.h"
#include "board.h"
#if HAS_LORA
#include "rns_node.h"
#endif
#if HAS_TOUCH_UI
#include "watch_ui.h"
#endif
#include <ESPAsyncWebServer.h>
#include <FS.h>
#include <Update.h>
#include <esp_app_format.h>
#include <ArduinoJson.h>
#include <esp_heap_caps.h>
#include <algorithm>

// Dashboard embedded at build time (platformio.ini: board_build.embed_txtfiles).
extern const uint8_t index_html_start[] asm("_binary_data_index_html_start");
extern const uint8_t index_html_end[]   asm("_binary_data_index_html_end");

static AsyncWebServer s_server(80);
static AsyncWebSocket s_ws("/ws");

// ---------------------------------------------------------------------------
// ArduinoJson allocator that keeps every JSON node in PSRAM.
// ---------------------------------------------------------------------------
struct PsramAllocator : ArduinoJson::Allocator {
  void* allocate(size_t n) override { return heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT); }
  void deallocate(void* p) override { heap_caps_free(p); }
  void* reallocate(void* p, size_t n) override {
    return heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }
};
static PsramAllocator s_psram;
static JsonDocument*  s_doc = nullptr;      // reused for every frame
static char*          s_out = nullptr;      // PSRAM serialization buffer
static uint16_t*      s_order = nullptr;    // PSRAM scratch for device sort
static volatile uint16_t s_alertCount = 0;
static uint64_t       s_detailKey = 0;      // device row expanded in the dashboard (history sent for it)

// Firmware update state (AsyncTCP task only, except s_rebootAtMs).
static bool              s_otaActive = false, s_otaOk = false;
static char              s_otaErr[96] = "";
static volatile uint32_t s_rebootAtMs = 0;

static constexpr const char* FW_BUILD = __DATE__ " " __TIME__;

// ---------------------------------------------------------------------------
// WS command queue: parsed in the AsyncTCP task, applied in the broadcaster task.
// ---------------------------------------------------------------------------
enum CmdType : uint8_t { CMD_IGNORE, CMD_LOCK, CMD_MOVING, CMD_CLEAR_IGNORED, CMD_ECO, CMD_HIDDEN, CMD_STEALTH,
                         CMD_DETAIL, CMD_SD_RETRY };
struct WsCommand { CmdType type; bool on; uint64_t key; };
static QueueHandle_t s_cmdQueue = nullptr;

static void handleWsText(const char* data, size_t len) {
  JsonDocument doc;   // tiny, short-lived
  if (deserializeJson(doc, data, len)) return;
  const char* cmd = doc["cmd"] | "";
  if (!strcmp(cmd, "time")) {                       // phone wall clock for SD timestamps
    uint32_t ts = doc["ts"] | 0;
    if (ts > 1700000000UL) SdLogger::setWallClock(ts);
#if HAS_TOUCH_UI
    if (doc["tz"].is<int>()) WatchUi::setTzOffsetMin(doc["tz"].as<int>());   // minutes east of UTC
#endif
    return;
  }
  if (!strcmp(cmd, "wifi")) {                       // {"cmd":"wifi","ssid":"...","pass":"..."}
    const char* ssid = doc["ssid"] | (const char*)nullptr;
    const char* pass = doc["pass"] | (const char*)nullptr;
    Serial.printf("[ws] wifi request: ssid='%s' password %u chars\n", ssid ? ssid : "(unchanged)",
                  pass ? (unsigned)strlen(pass) : 0);   // never log the password itself
    Power::requestWifi(ssid, pass);
    return;                                         // validated + queued; applied in loop()
  }
#if HAS_LORA
  if (!strcmp(cmd, "rns")) {                        // {"cmd":"rns","op":"auth","h":"<hash>","on":true}
    const char* op = doc["op"] | "";
    const char* h  = doc["h"] | "";
    if      (!strcmp(op, "announce")) RnsNode::requestAnnounce();
    else if (!strcmp(op, "auth"))     RnsNode::requestAuthorize(h, doc["on"] | false);
    else if (!strcmp(op, "notify"))   RnsNode::requestNotify(h, doc["on"] | false);
    else if (!strcmp(op, "report"))   RnsNode::requestReport(h, doc["min"] | 0);
    else if (!strcmp(op, "test"))     RnsNode::requestTest(h);
    else if (!strcmp(op, "radio"))    RnsNode::requestRadio(doc["freq"] | 0.0f, doc["bw"] | 125.0f,
                                                            doc["sf"] | 0, doc["cr"] | 5, doc["tx"] | 0);
    else if (!strcmp(op, "name"))     RnsNode::requestName(doc["name"] | "");
    else if (!strcmp(op, "ann_int"))  RnsNode::requestAnnounceInterval(doc["min"] | 0);
    else if (!strcmp(op, "enable"))   RnsNode::requestEnabled(doc["on"] | false);
    return;
  }
#endif
  WsCommand c{};
  c.key = Persistence::hexToKey(doc["k"] | "");
  c.on  = doc["on"] | false;
  if      (!strcmp(cmd, "ignore"))        c.type = CMD_IGNORE;
  else if (!strcmp(cmd, "lock"))          c.type = CMD_LOCK;
  else if (!strcmp(cmd, "moving"))        c.type = CMD_MOVING;
  else if (!strcmp(cmd, "clear_ignored")) c.type = CMD_CLEAR_IGNORED;
  else if (!strcmp(cmd, "eco"))           c.type = CMD_ECO;
  else if (!strcmp(cmd, "hidden"))        c.type = CMD_HIDDEN;
  else if (!strcmp(cmd, "stealth"))       c.type = CMD_STEALTH;
  else if (!strcmp(cmd, "detail"))        c.type = CMD_DETAIL;
  else if (!strcmp(cmd, "sd_retry"))      c.type = CMD_SD_RETRY;
  else return;
  xQueueSend(s_cmdQueue, &c, 0);
}

static void onWsEvent(AsyncWebSocket*, AsyncWebSocketClient* client, AwsEventType type,
                      void* arg, uint8_t* data, size_t len) {
  switch (type) {
    case WS_EVT_CONNECT:
      log_i("WS client #%u connected", client->id());
      break;
    case WS_EVT_DISCONNECT:
      log_i("WS client #%u disconnected", client->id());
      break;
    case WS_EVT_DATA: {
      auto* info = static_cast<AwsFrameInfo*>(arg);
      // Commands are tiny: only accept complete, unfragmented text frames.
      if (info->final && info->index == 0 && info->len == len && info->opcode == WS_TEXT && len < 256)   // wifi cmd max ~140 B
        handleWsText(reinterpret_cast<const char*>(data), len);
      else
        Serial.printf("[ws] ignored frame: final=%d index=%u len=%u/%u opcode=%u\n", info->final,
                      (unsigned)info->index, (unsigned)len, (unsigned)info->len, info->opcode);
      break;
    }
    default: break;
  }
}

// ---------------------------------------------------------------------------
// Captive portal: any OS connectivity probe or unknown URL -> dashboard.
// ---------------------------------------------------------------------------
static void redirectToPortal(AsyncWebServerRequest* req) {
  req->redirect("http://192.168.4.1/");
}

static void serveIndex(AsyncWebServerRequest* req) {
  size_t len = (index_html_end - index_html_start) - 1;   // embed_txtfiles appends a NUL
  AsyncWebServerResponse* r = req->beginResponse(200, "text/html", index_html_start, len);
  r->addHeader("Cache-Control", "no-store");
  req->send(r);
}

// ---------------------------------------------------------------------------
// Frame building helpers (called with the registry lock held)
// ---------------------------------------------------------------------------
static uint8_t priority(const TrackedDevice& d) {
  if (d.is_following) return 0;
  if (Persistence::lockKey() == d.key) return 1;
  if (Fingerprinter::isTracker(d.type) || Fingerprinter::isDrone(d.type)) return 2;
  if (Fingerprinter::isSurveillance(d.type)) return 3;
  return 4;
}

static DetectionEvent asEvent(const TrackedDevice& d) {
  DetectionEvent ev{};
  memcpy(ev.mac, d.mac, 6);
  ev.type = d.type; ev.flags = d.flags; ev.company_id = d.company_id;
  return ev;
}

static void fillDevice(JsonObject o, const TrackedDevice& d, uint32_t now) {
  char id[20], k[17];
  Persistence::displayId(d, id);
  Persistence::keyToHex(d.key, k);
  DetectionEvent ev = asEvent(d);
  o["id"]         = id;
  o["k"]          = k;
  o["type"]       = Fingerprinter::typeName(d.type);
  o["vendor"]     = Fingerprinter::vendorFor(ev);
  if (d.name[0]) o["name"] = d.name;
  o["rssi"]       = d.last_rssi;
  o["min"]        = d.min_rssi;
  o["max"]        = d.max_rssi;
  o["spread"]     = d.ema_max - d.ema_min;
  o["buckets"]    = Persistence::bucketsSeen(d, now);
  o["bf"]         = d.bucket_flags;
  o["duration_m"] = (d.last_seen_ms - d.first_seen_ms) / 60000;
  o["age_s"]      = (now - d.last_seen_ms) / 1000;
  o["n"]          = d.sighting_count;
  if (d.user_ignored) o["ign"] = true;
  if (d.is_following) o["fol"] = true;
  if (d.flags & DF_RANDOM_ADDR) o["rnd"] = true;
  if (d.flags & DF_FINDMY_SEPARATED)  o["fm"] = "separated";
  if (d.flags & DF_FINDMY_NEAR_OWNER) o["fm"] = "near_owner";
  if (d.findmy_status) o["bat"] = (d.findmy_status >> 6) & 0x03;   // 0 full .. 3 critical
  if (d.type == DEV_DRONE_REMOTE_ID)
    if (const DroneInfo* rid = RemoteId::find(d.key)) RemoteId::toJson(o["rid"].to<JsonObject>(), *rid, now);
}

static void fillHistory(JsonArray a, const TrackedDevice& d, uint32_t now) {
  int8_t h[HIST_MINUTES];
  Persistence::history(d, now, h);
  for (size_t i = 0; i < HIST_MINUTES; ++i) a.add(h[i]);
}

// ---------------------------------------------------------------------------
// SD log files: list / download / delete (only while the card is logging).
// ---------------------------------------------------------------------------
static void handleLogList(AsyncWebServerRequest* req) {
  JsonDocument doc(&s_psram);
  doc["st"]   = SdLogger::stateName();
  doc["sess"] = SdLogger::session();
  SdLogger::listLogs(doc["files"].to<JsonArray>());
  AsyncResponseStream* res = req->beginResponseStream("application/json");
  res->addHeader("Cache-Control", "no-store");
  serializeJson(doc, *res);
  req->send(res);
}

static void handleLogDownload(AsyncWebServerRequest* req) {
  char path[64];
  const AsyncWebParameter* p = req->getParam("name");
  fs::FS* fsys = SdLogger::filesystem();
  if (!p || !fsys || !SdLogger::logPath(p->value().c_str(), path, sizeof(path)) || !fsys->exists(path)) {
    req->send(404, "text/plain", "Log not found (is the SD card logging?)");
    return;
  }
  req->send(*fsys, path, "text/csv", /*download=*/true);
}

static void handleLogDelete(AsyncWebServerRequest* req) {
  const AsyncWebParameter* p = req->getParam("name");
  if (!p) { req->send(400, "text/plain", "missing name"); return; }
  bool ok = SdLogger::deleteLog(p->value().c_str());
  req->send(ok ? 200 : 409, "text/plain", ok ? "deleted" : "not deleted (current session, missing, or no card)");
}

// ---------------------------------------------------------------------------
// Firmware update (OTA) over the SoftAP. Only allowed when the Wi-Fi network
// has a password, so a passer-by on an open AP cannot flash the device.
// ---------------------------------------------------------------------------
static void otaFail(const char* why) {
  strlcpy(s_otaErr, why, sizeof(s_otaErr));
  if (s_otaActive) Update.abort();
  s_otaActive = false;
  s_otaOk = false;
  Serial.printf("[ota] failed: %s\n", why);
}

static void handleOtaUpload(AsyncWebServerRequest* req, const String& filename, size_t index,
                            uint8_t* data, size_t len, bool final) {
  if (index == 0) {
    s_otaOk = false;
    s_otaErr[0] = 0;
    if (s_otaActive) { otaFail("another update was already running"); return; }
    if (!Power::secured()) { otaFail("Set a Wi-Fi password before updating firmware"); return; }
    // ESP-IDF app image header: magic 0xE9 at byte 0, chip ID (LE) at byte 12.
    if (len < 16 || data[0] != ESP_IMAGE_HEADER_MAGIC) { otaFail("Not an ESP32 firmware image (.bin)"); return; }
    if ((data[12] | (data[13] << 8)) != ESP_CHIP_ID_ESP32S3) { otaFail("Firmware is not built for the ESP32-S3"); return; }
    if (!Update.begin(UPDATE_SIZE_UNKNOWN, U_FLASH)) { otaFail(Update.errorString()); return; }
    s_otaActive = true;
    Serial.printf("[ota] receiving %s\n", filename.c_str());
  }
  if (!s_otaActive) return;
  if (Update.write(data, len) != len) { otaFail(Update.errorString()); return; }
  if (final) {
    s_otaActive = false;
    if (Update.end(true)) {
      s_otaOk = true;
      Serial.printf("[ota] %u bytes written, verified\n", (unsigned)(index + len));
    } else {
      otaFail(Update.errorString());
    }
  }
}

static void handleOtaDone(AsyncWebServerRequest* req) {
  if (s_otaActive) otaFail("upload ended early");   // client disconnected mid-file
  bool ok = s_otaOk;
  AsyncWebServerResponse* r = req->beginResponse(ok ? 200 : 400, "text/plain",
                                                 ok ? "OK: restarting" : (s_otaErr[0] ? s_otaErr : "No firmware file received"));
  r->addHeader("Connection", "close");
  req->send(r);
  if (ok) s_rebootAtMs = millis() + 1500;   // let the response go out first
}

// ---------------------------------------------------------------------------
namespace WebUi {

void begin() {
  s_doc   = new JsonDocument(&s_psram);
  s_out   = static_cast<char*>(heap_caps_malloc(JSON_OUT_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  s_order = static_cast<uint16_t*>(heap_caps_malloc(sizeof(uint16_t) * MAX_TRACKED_DEVICES,
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  s_cmdQueue = xQueueCreate(16, sizeof(WsCommand));

  s_ws.onEvent(onWsEvent);
  s_server.addHandler(&s_ws);

  s_server.on("/", HTTP_GET, serveIndex);
  s_server.on("/index.html", HTTP_GET, serveIndex);
  // OS captive-portal probes (Apple, Android, Windows, Firefox)
  for (const char* p : { "/hotspot-detect.html", "/library/test/success.html", "/generate_204",
                         "/gen_204", "/connecttest.txt", "/ncsi.txt", "/redirect",
                         "/canonical.html", "/success.txt" })
    s_server.on(p, HTTP_ANY, redirectToPortal);
  s_server.on("/api/logs", HTTP_GET, handleLogList);
  s_server.on("/api/log", HTTP_GET, handleLogDownload);
  s_server.on("/api/log/delete", HTTP_POST, handleLogDelete);
  s_server.on("/update", HTTP_POST, handleOtaDone, handleOtaUpload);
  s_server.on("/favicon.ico", HTTP_GET, [](AsyncWebServerRequest* r) { r->send(204); });
  s_server.onNotFound(redirectToPortal);
  s_server.begin();
}

void processCommands() {
  WsCommand c;
  while (xQueueReceive(s_cmdQueue, &c, 0) == pdTRUE) {
    switch (c.type) {
      case CMD_IGNORE:        Persistence::setIgnored(c.key, c.on); break;
      case CMD_LOCK:          Persistence::setLockKey(c.key);       break;
      case CMD_MOVING:        Persistence::setMovingMode(c.on);     break;
      case CMD_CLEAR_IGNORED: Persistence::clearIgnored();          break;
      case CMD_ECO:           Power::requestEco(c.on);              break;
      case CMD_HIDDEN:        Power::requestHidden(c.on);           break;
      case CMD_STEALTH:       Power::requestStealth(c.on);          break;
      case CMD_DETAIL:        s_detailKey = c.key;                  break;
      case CMD_SD_RETRY:      SdLogger::requestRetry();             break;
    }
  }
}

void broadcastState() {
  if (!s_doc || !s_out) return;
  uint32_t now = millis();
  size_t len = 0;

  if (!Persistence::lock(pdMS_TO_TICKS(100))) return;
  {
    TrackedDevice* reg = Persistence::registry();
    JsonDocument& doc = *s_doc;
    doc.clear();
    doc["t"]             = "state";
    doc["uptime_s"]      = now / 1000;
    doc["active_bucket"] = Persistence::currentBucket(now);
    doc["bucket_ms"]     = BUCKET_DURATION_MS;
    doc["moving"]        = Persistence::movingMode();
    doc["ignored"]       = Persistence::ignoredCount();
    doc["eco"]           = Power::eco();
#if BOARD_HAS_LED
    doc["stealth"]       = Power::stealth();   // only on boards with a status LED
#endif
    {
      JsonObject sd = doc["sd"].to<JsonObject>();
      sd["st"] = SdLogger::stateName();
      if (uint32_t mb = SdLogger::cardMb()) sd["mb"] = mb;
      if (SdLogger::active()) {
        sd["sess"] = SdLogger::session();
        sd["rows"] = SdLogger::rowsWritten();
      }
    }
    doc["fw"] = FW_BUILD;
    doc["board"] = BOARD_NAME;
    doc["board_label"] = BOARD_LABEL;
#if HAS_LORA
    RnsNode::toJson(doc["rns"].to<JsonObject>());
#endif
    doc["hidden"]        = Power::hidden();
    char ssid[33];
    Power::ssidCopy(ssid);
    doc["ssid"]          = ssid;      // copied (not a pointer) into the document
    doc["secured"]       = Power::secured();   // the password itself is never sent
    if (uint32_t s = Power::apIdleRemainingS()) doc["ap_idle_s"] = s;
    if (Battery::present()) {
      JsonObject b = doc["batt"].to<JsonObject>();
      b["mv"]  = Battery::millivolts();
      b["pct"] = Battery::percent();
    }

    TypeCounts tc = Persistence::counts(now);
    JsonObject counts = doc["counts"].to<JsonObject>();
    counts["airtag"]       = tc.airtag;
    counts["findmy"]       = tc.findmy;
    counts["smarttag"]     = tc.smarttag;
    counts["tile"]         = tc.tile;
    counts["meta_glasses"] = tc.meta_glasses;
    counts["axon"]         = tc.axon;
    counts["flock"]        = tc.flock;
    counts["drone"]        = tc.drone;
    counts["randomized"]   = tc.randomized;
    counts["total"]        = tc.total;
    counts["tracked"]      = tc.tracked;

    // Alerts: every active FOLLOWING_ALERT (already excludes ignored devices).
    JsonArray alerts = doc["alerts"].to<JsonArray>();
    uint16_t nAlerts = 0;
    size_t nCand = 0;
    uint64_t lk = Persistence::lockKey();
    for (size_t i = 0; i < MAX_TRACKED_DEVICES; ++i) {
      const TrackedDevice& d = reg[i];
      if (!d.key) continue;
      if (d.is_following) {
        nAlerts++;
        char id[20], k[17];
        Persistence::displayId(d, id);
        Persistence::keyToHex(d.key, k);
        DetectionEvent ev = asEvent(d);
        JsonObject a = alerts.add<JsonObject>();
        a["id"] = id; a["k"] = k;
        a["type"]       = Fingerprinter::typeName(d.type);
        a["vendor"]     = Fingerprinter::vendorFor(ev);
        a["rssi"]       = d.last_rssi;
        a["buckets"]    = Persistence::bucketsSeen(d, now);
        a["duration_m"] = (d.last_seen_ms - d.first_seen_ms) / 60000;
        fillHistory(a["h"].to<JsonArray>(), d, now);
      }
      // Device list candidates: currently visible, alerting, or locked.
      if (now - d.last_seen_ms <= ACTIVE_DEVICE_MS || d.is_following || d.key == lk)
        s_order[nCand++] = (uint16_t)i;
    }
    s_alertCount = nAlerts;

    std::sort(s_order, s_order + nCand, [reg](uint16_t a, uint16_t b) {
      uint8_t pa = priority(reg[a]), pb = priority(reg[b]);
      if (pa != pb) return pa < pb;
      return reg[a].rssi_ema > reg[b].rssi_ema;
    });

    JsonArray devices = doc["devices"].to<JsonArray>();
    size_t nOut = std::min(nCand, (size_t)WS_MAX_DEVICES_FRAME);
    for (size_t i = 0; i < nOut; ++i) fillDevice(devices.add<JsonObject>(), reg[s_order[i]], now);
    doc["devices_total"] = nCand;

    if (s_detailKey) {
      if (const TrackedDevice* d = Persistence::find(s_detailKey)) {
        JsonObject det = doc["detail"].to<JsonObject>();
        char k[17];
        Persistence::keyToHex(d->key, k);
        det["k"]     = k;
        det["first"] = (now - d->first_seen_ms) / 1000;   // seconds since first seen
        fillHistory(det["h"].to<JsonArray>(), *d, now);
      }
    }

    JsonObject st = doc["stats"].to<JsonObject>();
    st["adv"]   = BleScanner::advertisementsSeen();
    st["drop"]  = BleScanner::eventsDropped();
    st["heap"]  = ESP.getFreeHeap();
    st["psram"] = ESP.getFreePsram();
    st["clients"] = s_ws.count();

    len = serializeJson(doc, s_out, JSON_OUT_BUF_SIZE);
  }
  Persistence::unlock();

  // Network I/O strictly outside the registry lock.
  if (len && len < JSON_OUT_BUF_SIZE && s_ws.count() && s_ws.availableForWriteAll())
    s_ws.textAll(s_out, len);
}

void broadcastLock() {
  uint64_t lk = Persistence::lockKey();
  if (!lk || !s_ws.count()) return;
  char buf[160];
  int len = 0;
  uint32_t now = millis();
  if (!Persistence::lock(pdMS_TO_TICKS(20))) return;
  if (const TrackedDevice* d = Persistence::find(lk)) {
    char k[17];
    Persistence::keyToHex(lk, k);
    len = snprintf(buf, sizeof(buf),
                   "{\"t\":\"lock\",\"k\":\"%s\",\"rssi\":%d,\"ema\":%.1f,\"age_ms\":%lu,\"n\":%lu}",
                   k, d->last_rssi, d->rssi_ema, (unsigned long)(now - d->last_seen_ms),
                   (unsigned long)d->sighting_count);
  }
  Persistence::unlock();
  if (len > 0 && s_ws.availableForWriteAll()) s_ws.textAll(buf, len);
}

void cleanup()          { s_ws.cleanupClients(AP_MAX_CLIENTS + 1); }
uint16_t clientCount()  { return s_ws.count(); }
bool rebootDue()        { uint32_t t = s_rebootAtMs; return t && (int32_t)(millis() - t) >= 0; }
uint16_t alertCount()   { return s_alertCount; }

}  // namespace WebUi
