// ---------------------------------------------------------------------------
// power.cpp — see power.h.
// ---------------------------------------------------------------------------
#include "power.h"
#include "config.h"
#include "ble_scanner.h"
#include "persistence.h"
#include <Arduino.h>
#include <WiFi.h>
#include <DNSServer.h>
#include <Preferences.h>

static DNSServer s_dns;

static bool s_eco = false, s_hidden = false, s_apOn = false;
static volatile int8_t s_reqEco = -1, s_reqHidden = -1;   // -1 = no pending request

static uint32_t s_lastClientMs = 0;      // last time a client was connected (or AP woke)
static bool     s_fullScan = true;       // current BLE duty: true = normal, false = eco
static bool     s_btnPrev = true;
static uint32_t s_btnChangeMs = 0;

// ---------------------------------------------------------------------------
static void saveSettings() {
  Preferences p;
  if (p.begin("blefp", false)) {
    p.putBool("eco", s_eco);
    p.putBool("hidden", s_hidden);
    p.end();
  }
}

static void loadSettings() {
  Preferences p;
  if (p.begin("blefp", true)) {
    s_eco    = p.getBool("eco", false);
    s_hidden = p.getBool("hidden", AP_HIDDEN_DEFAULT);
    p.end();
  }
}

static void apStart() {
  IPAddress ip(AP_IP_OCTETS);
  WiFi.mode(WIFI_AP);
  WiFi.softAPConfig(ip, ip, IPAddress(255, 255, 255, 0));
  const char* pass = strlen(AP_PASSWORD) >= 8 ? AP_PASSWORD : nullptr;
  WiFi.softAP(AP_SSID, pass, AP_CHANNEL, s_hidden ? 1 : 0, AP_MAX_CLIENTS);
  WiFi.setTxPower(s_eco ? ECO_WIFI_TX_POWER : WIFI_POWER_19_5dBm);
  s_dns.setErrorReplyCode(DNSReplyCode::NoError);
  s_dns.start(DNS_PORT, "*", ip);   // captive portal: every hostname -> 192.168.4.1
  s_apOn = true;
  s_lastClientMs = millis();
  Serial.printf("[ap] '%s'%s at %s (%s)\n", AP_SSID, s_hidden ? " [hidden]" : "",
                ip.toString().c_str(), pass ? "WPA2" : "open");
}

static void apStop(const char* why) {
  s_dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);
  s_apOn = false;
  Serial.printf("[ap] off (%s)\n", why);
}

static void applyScanDuty() {
  bool full = !s_eco || Persistence::lockKey() != 0;   // Geiger lock needs fast RSSI
  if (full == s_fullScan) return;
  s_fullScan = full;
  if (full) BleScanner::setDuty(SCAN_INTERVAL_MS, SCAN_WINDOW_MS);
  else      BleScanner::setDuty(ECO_SCAN_INTERVAL_MS, ECO_SCAN_WINDOW_MS);
}

static void applyProfile() {
  setCpuFrequencyMhz(s_eco ? ECO_CPU_MHZ : 240);
  if (s_apOn) WiFi.setTxPower(s_eco ? ECO_WIFI_TX_POWER : WIFI_POWER_19_5dBm);
  // BLE scan duty is applied by update() (BLE isn't running yet during begin()).
  Serial.printf("[pwr] eco %s, cpu %lu MHz\n", s_eco ? "ON" : "off", (unsigned long)getCpuFrequencyMhz());
}

// BOOT button (active LOW), debounced; true on press edge.
static bool buttonPressed(uint32_t now) {
  bool level = digitalRead(BOOT_BUTTON_PIN);
  if (level == s_btnPrev || now - s_btnChangeMs < 50) return false;
  s_btnPrev = level;
  s_btnChangeMs = now;
  return level == LOW;
}

// ---------------------------------------------------------------------------
namespace Power {

void begin() {
  pinMode(BOOT_BUTTON_PIN, INPUT_PULLUP);
  loadSettings();
  apStart();
  applyProfile();
}

void update(uint16_t wsClients, uint16_t alerts) {
  uint32_t now = millis();

  // Apply requests posted from the WebSocket task.
  int8_t r = s_reqEco;
  if (r >= 0) {
    s_reqEco = -1;
    if ((bool)r != s_eco) { s_eco = r; saveSettings(); applyProfile(); }
  }
  r = s_reqHidden;
  if (r >= 0) {
    s_reqHidden = -1;
    if ((bool)r != s_hidden) {
      s_hidden = r; saveSettings();
      if (s_apOn) { apStop("restart for SSID visibility"); apStart(); }   // SSID visibility needs an AP restart
    }
  }

  applyScanDuty();   // follows Geiger lock open/close

  bool wake = buttonPressed(now) || alerts > 0;
  if (!s_apOn) {
    if (wake || !s_eco) {
      Serial.println(!s_eco ? "[ap] on (eco off)" : alerts ? "[ap] on (FOLLOWING alert)" : "[ap] on (button)");
      apStart();
    }
    return;
  }

  if (wsClients || WiFi.softAPgetStationNum() || wake) s_lastClientMs = now;
  if (s_eco && now - s_lastClientMs >= ECO_AP_IDLE_MS) apStop("eco idle");
}

void processDns() { if (s_apOn) s_dns.processNextRequest(); }

void requestEco(bool on)    { s_reqEco = on; }
void requestHidden(bool on) { s_reqHidden = on; }
bool eco()                  { return s_eco; }
bool hidden()               { return s_hidden; }
bool apOn()                 { return s_apOn; }

uint32_t apIdleRemainingS() {
  if (!s_eco || !s_apOn) return 0;
  uint32_t idle = millis() - s_lastClientMs;
  return idle >= ECO_AP_IDLE_MS ? 0 : (ECO_AP_IDLE_MS - idle) / 1000;
}

}  // namespace Power
