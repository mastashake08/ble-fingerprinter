// ---------------------------------------------------------------------------
// oled_status.cpp — see oled_status.h.
// ---------------------------------------------------------------------------
#include "board.h"
#if HAS_OLED
#include "oled_status.h"
#include "config.h"
#include "persistence.h"
#include "fingerprinter.h"
#include "remote_id.h"
#include "battery.h"
#include "power.h"
#include "sd_logger.h"
#if HAS_LORA
#include "rns_node.h"
#endif
#include <Arduino.h>
#include <Wire.h>
#include <U8g2lib.h>

#define OLED_ECO_TIMEOUT_MS  30000UL   // Eco mode: screen off after this idle time
#define OLED_DIM_MS          30000UL   // otherwise: dim after this idle time
#define OLED_CONTRAST        180
#define OLED_CONTRAST_DIM    1
#define OLED_FLASH_MS        8000UL
#define OLED_PAGES           4

static U8G2_SSD1306_128X64_NONAME_F_HW_I2C s_u8(U8G2_R0, OLED_RST, OLED_SCL, OLED_SDA);

struct OledRow { char label[14]; char id[8]; int8_t rssi; bool fol; };

static uint8_t    s_page = 0;
static bool       s_on = true;
static bool       s_dim = false;
static uint32_t   s_lastPress = 0;
static uint32_t   s_flashUntil = 0;
static char       s_flashLine[24] = "";
static TypeCounts s_c = {};
static uint16_t   s_alerts = 0, s_drones = 0;
static OledRow    s_rows[4];
static int        s_nRows = 0;

// ---------------------------------------------------------------------------
static void shortId(const TrackedDevice& d, char out[8]) {
  char id[20];
  Persistence::displayId(d, id);
  size_t n = strlen(id);
  strlcpy(out, n > 5 ? id + n - 5 : id, 8);   // "22:33" or the end of "FM-xxxxxxxx"
}

static void snapshot() {
  uint32_t now = millis();
  if (!Persistence::lock(pdMS_TO_TICKS(50))) return;
  s_c = Persistence::counts(now);
  s_drones = RemoteId::count();
  TrackedDevice* reg = Persistence::registry();
  // Top 4: Following first, then trackers / surveillance, by smoothed RSSI.
  float best[4]; s_nRows = 0;
  uint16_t alerts = 0;
  for (size_t i = 0; i < MAX_TRACKED_DEVICES; ++i) {
    const TrackedDevice& d = reg[i];
    if (!d.key) continue;
    if (d.is_following) alerts++;
    bool active = now - d.last_seen_ms <= ACTIVE_DEVICE_MS;
    bool interesting = d.is_following ||
        (active && !d.user_ignored && (Fingerprinter::isTracker(d.type) || Fingerprinter::isSurveillance(d.type) ||
                                       d.type == DEV_META_SMART_GLASSES || d.type == DEV_DRONE_REMOTE_ID));
    if (!interesting) continue;
    float score = d.rssi_ema + (d.is_following ? 1000.f : 0.f);
    int pos = s_nRows;
    while (pos > 0 && best[pos - 1] < score) pos--;
    if (pos >= 4) continue;
    for (int k = min(s_nRows, 3); k > pos; --k) { s_rows[k] = s_rows[k - 1]; best[k] = best[k - 1]; }
    OledRow& r = s_rows[pos];
    strlcpy(r.label, Fingerprinter::shortLabel(d.type), sizeof(r.label));
    shortId(d, r.id);
    r.rssi = d.last_rssi; r.fol = d.is_following;
    best[pos] = score;
    if (s_nRows < 4) s_nRows++;
  }
  s_alerts = alerts;
  Persistence::unlock();
}

// ---------------------------------------------------------------------------
static void topBar() {
  char b[24];
  s_u8.setFont(u8g2_font_5x8_tf);
  uint32_t wc = SdLogger::wallClock();
  uint32_t up = millis() / 1000;
  if (wc) snprintf(b, sizeof(b), "%02lu:%02lu UTC", (unsigned long)(wc / 3600 % 24), (unsigned long)(wc / 60 % 60));
  else snprintf(b, sizeof(b), "up %luh%02lu", (unsigned long)(up / 3600), (unsigned long)(up / 60 % 60));
  s_u8.drawStr(0, 7, b);
  int x = 128;
  if (Battery::present()) {
    snprintf(b, sizeof(b), "%u%%%s", Battery::percent(), Battery::charging() ? "+" : "");
    x -= s_u8.getStrWidth(b); s_u8.drawStr(x, 7, b); x -= 4;
  }
  snprintf(b, sizeof(b), "%u/%u", s_page + 1, OLED_PAGES);
  x -= s_u8.getStrWidth(b); s_u8.drawStr(x, 7, b);
  s_u8.drawHLine(0, 9, 128);
}

static void pageStatus(uint32_t now) {
  char b[32];
  bool flash = now < s_flashUntil;
  if (s_alerts || flash) {
    bool inv = !flash || (now / 400) % 2;
    if (inv) { s_u8.drawRBox(0, 12, 128, 18, 3); s_u8.setDrawColor(0); }
    else s_u8.drawRFrame(0, 12, 128, 18, 3);
    s_u8.setFont(u8g2_font_helvB10_tf);
    snprintf(b, sizeof(b), "%u FOLLOWING", s_alerts ? s_alerts : 1);
    s_u8.drawStr((128 - s_u8.getStrWidth(b)) / 2, 26, b);
    s_u8.setDrawColor(1);
  } else {
    s_u8.setFont(u8g2_font_helvB10_tf);
    const char* t = Persistence::movingMode() ? "No alerts (moving)" : "No alerts";
    if (s_u8.getStrWidth(t) > 128) t = "No alerts";
    s_u8.drawStr((128 - s_u8.getStrWidth(t)) / 2, 26, t);
  }
  s_u8.setFont(u8g2_font_6x10_tf);
  if (flash && s_flashLine[0]) {
    s_u8.drawStr(0, 42, s_flashLine);
  } else {
    unsigned trk = s_c.airtag + s_c.findmy + s_c.smarttag + s_c.tile;
    unsigned surv = s_c.axon + s_c.flock;
    snprintf(b, sizeof(b), "Trk %u Surv %u Drn %u", trk, surv, s_drones);
    s_u8.drawStr(0, 42, b);
  }
  snprintf(b, sizeof(b), "Nearby %u  Meta %u", s_c.total, s_c.meta_glasses);
  s_u8.drawStr(0, 53, b);
#if HAS_LORA
  RnsNode::Summary r = RnsNode::summary();
  if (!r.enabled) snprintf(b, sizeof(b), "LoRa off");
  else if (!r.online) snprintf(b, sizeof(b), "LoRa: no radio");
  else if (r.lastRxAgoS != UINT32_MAX) snprintf(b, sizeof(b), "LoRa rx%lu tx%lu %ddBm", (unsigned long)r.rx, (unsigned long)r.tx, (int)lroundf(r.lastRssi));
  else snprintf(b, sizeof(b), "LoRa ok rx%lu tx%lu", (unsigned long)r.rx, (unsigned long)r.tx);
#else
  snprintf(b, sizeof(b), "Wi-Fi %s", Power::apOn() ? "on" : "off");
#endif
  s_u8.setFont(u8g2_font_5x8_tf);
  s_u8.drawStr(0, 63, b);
}

static void pageAlerts() {
  s_u8.setFont(u8g2_font_6x10_tf);
  if (!s_nRows) {
    s_u8.drawStr(0, 30, "No alerts, trackers");
    s_u8.drawStr(0, 42, "or surveillance gear");
    s_u8.drawStr(0, 54, "in range.");
    return;
  }
  char b[32];
  for (int i = 0; i < s_nRows; ++i) {
    const OledRow& r = s_rows[i];
    int y = 21 + i * 12;
    if (r.fol) { s_u8.drawBox(0, y - 9, 128, 11); s_u8.setDrawColor(0); }
    snprintf(b, sizeof(b), "%-9.9s %-5s%4d", r.label, r.id, r.rssi);
    s_u8.drawStr(1, y, b);
    s_u8.setDrawColor(1);
  }
}

static void pageLora() {
#if HAS_LORA
  RnsNode::Summary r = RnsNode::summary();
  char b[40];
  s_u8.setFont(u8g2_font_6x10_tf);
  snprintf(b, sizeof(b), "%.3f SF%u %ddBm", r.freqMhz, r.sf, r.txDbm);
  s_u8.drawStr(0, 20, b);
  s_u8.setFont(u8g2_font_5x8_tf);
  s_u8.drawStr(0, 29, !r.enabled ? "Radio OFF" : r.online ? "Online - LXMF address:" : "Radio not found");
  char a[17] = "";
  memcpy(a, r.address, 16); s_u8.drawStr(0, 38, r.address[0] ? a : "starting...");
  if (r.address[0]) { memcpy(a, r.address + 16, 16); s_u8.drawStr(0, 46, a); }
  snprintf(b, sizeof(b), "rx %lu tx %lu ops %u peer %u", (unsigned long)r.rx, (unsigned long)r.tx, r.operators, r.peers);
  s_u8.drawStr(0, 55, b);
  if (r.lastRxAgoS != UINT32_MAX)
    snprintf(b, sizeof(b), "last %ddBm %.1fdB %lus", (int)lroundf(r.lastRssi), r.lastSnr, (unsigned long)min<uint32_t>(r.lastRxAgoS, 99999));
  else snprintf(b, sizeof(b), "nothing received yet");
  s_u8.drawStr(0, 63, b);
#endif
}

static void pageWifi() {
  char ssid[33], b[40];
  Power::ssidCopy(ssid);
  s_u8.setFont(u8g2_font_6x10_tf);
  s_u8.drawStr(0, 20, ssid);
  s_u8.setFont(u8g2_font_5x8_tf);
  snprintf(b, sizeof(b), "%s%s", Power::secured() ? "WPA2" : "open (no password)", Power::hidden() ? ", hidden" : "");
  s_u8.drawStr(0, 30, b);
  if (Power::apOn()) {
    s_u8.drawStr(0, 39, "AP on: http://192.168.4.1");
    if (uint32_t idle = Power::apIdleRemainingS()) { snprintf(b, sizeof(b), "eco: off in %lus", (unsigned long)idle); s_u8.drawStr(0, 48, b); }
  } else {
    s_u8.drawStr(0, 39, "AP off (eco). Press PRG");
    s_u8.drawStr(0, 48, "to turn Wi-Fi back on.");
  }
  snprintf(b, sizeof(b), "Eco %s Moving %s%s", Power::eco() ? "on" : "off", Persistence::movingMode() ? "on" : "off",
           Power::stealth() ? " Stealth" : "");
  s_u8.drawStr(0, 58, b);
}

// ---------------------------------------------------------------------------
static void setOn(bool on) {
  if (on == s_on) return;
  s_on = on;
  s_u8.setPowerSave(on ? 0 : 1);
}

static void setDim(bool dim) {
  if (dim == s_dim) return;
  s_dim = dim;
  s_u8.setContrast(dim ? OLED_CONTRAST_DIM : OLED_CONTRAST);
}

static void wake() { setOn(true); setDim(false); }

static void oledTask(void*) {
  uint32_t presses = Power::buttonPresses();
  uint32_t lastSnap = 0;
  for (;;) {
    uint32_t now = millis();

    uint32_t p = Power::buttonPresses();
    if (p != presses) {
      if (!s_on || s_dim) wake();   // a press on a dark or dimmed screen only wakes it
      else s_page = (s_page + (p - presses)) % OLED_PAGES;
      presses = p;
      s_lastPress = now;
    }

    TrackedDevice d;
    while (Persistence::popNewAlert(d, ALERT_SCREEN)) {
      char id[8]; shortId(d, id);
      snprintf(s_flashLine, sizeof(s_flashLine), "%.12s %s %d", Fingerprinter::shortLabel(d.type), id, d.last_rssi);
      s_flashUntil = now + OLED_FLASH_MS;
      s_page = 0;
      s_lastPress = now;
      wake();
    }

    if (Power::eco() && s_on && now - s_lastPress > OLED_ECO_TIMEOUT_MS && now > s_flashUntil && !s_alerts) setOn(false);
    if (!Power::eco() && !s_on) setOn(true);
    if (s_on && !s_dim && now - s_lastPress > OLED_DIM_MS && now > s_flashUntil) setDim(true);

    if (now - lastSnap >= 1000) { lastSnap = now; snapshot(); }

    if (s_on) {
      s_u8.clearBuffer();
      topBar();
      switch (s_page) {
        case 0: pageStatus(now); break;
        case 1: pageAlerts(); break;
        case 2: pageLora(); break;
        default: pageWifi(); break;
      }
      s_u8.sendBuffer();
    }
    vTaskDelay(pdMS_TO_TICKS(s_on ? 200 : 500));
  }
}

namespace OledStatus {

void begin() {
#ifdef VEXT_CTRL_PIN
  pinMode(VEXT_CTRL_PIN, OUTPUT);
  digitalWrite(VEXT_CTRL_PIN, LOW);   // Vext on: OLED power
  delay(50);
#endif
  if (!s_u8.begin()) { Serial.println("[oled] init failed"); return; }
  s_u8.setContrast(OLED_CONTRAST);
  s_u8.setFontMode(1);
  s_u8.clearBuffer();
  s_u8.setFont(u8g2_font_helvB10_tf);
  s_u8.drawStr(4, 28, "BLE Fingerprinter");
  s_u8.setFont(u8g2_font_5x8_tf);
  s_u8.drawStr(4, 44, "passive BLE scan starting");
  s_u8.sendBuffer();
  s_lastPress = millis();
  xTaskCreatePinnedToCore(oledTask, "oled", 4096, nullptr, 1, nullptr, CORE_NET);
  Serial.println("[oled] status screen on (PRG = next page)");
}

}  // namespace OledStatus
#endif  // HAS_OLED
