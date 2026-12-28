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
static bool s_stealth = false;                              // status LED off
static volatile int8_t s_reqEco = -1, s_reqHidden = -1, s_reqStealth = -1;   // -1 = no pending request

static char s_ssid[33] = AP_SSID, s_pass[64] = AP_PASSWORD;
static portMUX_TYPE s_wifiMux = portMUX_INITIALIZER_UNLOCKED;   // guards the pending fields below
static bool s_reqWifi = false;
static char s_reqSsid[33], s_reqPass[64];
static uint32_t s_btnDownMs = 0;
static bool     s_btnHoldFired = false;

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
    p.putBool("stealth", s_stealth);
    p.putString("ssid", s_ssid);
    p.putString("pass", s_pass);
    p.end();
  }
}

static void loadSettings() {
  Preferences p;
  if (p.begin("blefp", true)) {
    s_eco    = p.getBool("eco", false);
    s_hidden = p.getBool("hidden", AP_HIDDEN_DEFAULT);
    s_stealth = p.getBool("stealth", false);
    if (p.isKey("ssid")) p.getString("ssid", s_ssid, sizeof(s_ssid));
    if (p.isKey("pass")) p.getString("pass", s_pass, sizeof(s_pass));
    p.end();
  }
  if (!s_ssid[0]) strlcpy(s_ssid, AP_SSID, sizeof(s_ssid));
}

static void apStop(const char* why);

static void apStart() {
  IPAddress ip(AP_IP_OCTETS);
  WiFi.mode(WIFI_AP);
  WiFi.softAPConfig(ip, ip, IPAddress(255, 255, 255, 0));
  const char* pass = strlen(s_pass) >= 8 ? s_pass : nullptr;
  WiFi.softAP(s_ssid, pass, AP_CHANNEL, s_hidden ? 1 : 0, AP_MAX_CLIENTS);
  WiFi.setTxPower(s_eco ? ECO_WIFI_TX_POWER : WIFI_POWER_19_5dBm);
  s_dns.setErrorReplyCode(DNSReplyCode::NoError);
  s_dns.start(DNS_PORT, "*", ip);   // captive portal: every hostname -> 192.168.4.1
  s_apOn = true;
  s_lastClientMs = millis();
  Serial.printf("[ap] '%s'%s at %s (%s)\n", s_ssid, s_hidden ? " [hidden]" : "",
                ip.toString().c_str(), pass ? "WPA2" : "open");
}

// Apply new SSID / password / visibility to the running AP without cycling the
// Wi-Fi driver (a full off/on back-to-back races the driver's teardown and
// logs netstack registration errors). Connected phones are disconnected.
static void apReconfigure(const char* why) {
  const char* pass = strlen(s_pass) >= 8 ? s_pass : nullptr;
  if (!WiFi.softAP(s_ssid, pass, AP_CHANNEL, s_hidden ? 1 : 0, AP_MAX_CLIENTS)) {
    Serial.println("[ap] reconfigure failed — restarting Wi-Fi");
    apStop(why);
    apStart();
    return;
  }
  WiFi.setTxPower(s_eco ? ECO_WIFI_TX_POWER : WIFI_POWER_19_5dBm);
  s_lastClientMs = millis();
  Serial.printf("[ap] now '%s'%s (%s) — %s\n", s_ssid, s_hidden ? " [hidden]" : "", pass ? "WPA2" : "open", why);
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
static volatile bool s_reqWake = false;   // virtual button press (watch touchscreen)
static volatile uint32_t s_btnPresses = 0;   // press edges, for the OLED page button

static bool buttonPressed(uint32_t now) {
#if BOOT_BUTTON_PIN < 0
  (void)now;
  return false;
#else
  bool level = digitalRead(BOOT_BUTTON_PIN);
  if (level == s_btnPrev || now - s_btnChangeMs < 50) return false;
  s_btnPrev = level;
  s_btnChangeMs = now;
  if (level == LOW) { s_btnDownMs = now; s_btnHoldFired = false; s_btnPresses++; }
  return level == LOW;
#endif
}

static bool validSsid(const char* s) {
  size_t n = strlen(s);
  return n >= 1 && n <= 32;
}

static bool validPass(const char* s) {
  size_t n = strlen(s);
  if (n != 0 && (n < 8 || n > 63)) return false;
  for (; *s; ++s) if (*s < 0x20 || *s > 0x7e) return false;
  return true;
}

static void applyWifiRequest() {
  char ssid[33], pass[64];
  portENTER_CRITICAL(&s_wifiMux);
  bool pending = s_reqWifi;
  s_reqWifi = false;
  if (pending) { memcpy(ssid, s_reqSsid, sizeof(ssid)); memcpy(pass, s_reqPass, sizeof(pass)); }
  portEXIT_CRITICAL(&s_wifiMux);
  if (!pending || (!strcmp(ssid, s_ssid) && !strcmp(pass, s_pass))) return;
  portENTER_CRITICAL(&s_wifiMux);   // other tasks read s_ssid/s_pass via ssidCopy()/secured()
  strlcpy(s_ssid, ssid, sizeof(s_ssid));
  strlcpy(s_pass, pass, sizeof(s_pass));
  portEXIT_CRITICAL(&s_wifiMux);
  saveSettings();
  Serial.printf("[ap] settings saved: '%s' (%s)\n", s_ssid, s_pass[0] ? "WPA2" : "open");
  if (s_apOn) apReconfigure("new Wi-Fi settings");
}

// ---------------------------------------------------------------------------
namespace Power {

void begin() {
#if BOOT_BUTTON_PIN >= 0
  pinMode(BOOT_BUTTON_PIN, INPUT_PULLUP);
#endif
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
  r = s_reqStealth;
  if (r >= 0) {
    s_reqStealth = -1;
    if ((bool)r != s_stealth) {
      s_stealth = r; saveSettings();
      Serial.printf("[pwr] stealth mode %s (status LED %s)\n", s_stealth ? "ON" : "off", s_stealth ? "off" : "on");
    }
  }
  r = s_reqHidden;
  if (r >= 0) {
    s_reqHidden = -1;
    if ((bool)r != s_hidden) {
      s_hidden = r; saveSettings();
      if (s_apOn) apReconfigure("SSID visibility changed");
    }
  }

  bool pressed = buttonPressed(now);
  if (s_reqWake) { s_reqWake = false; pressed = true; }
  if (!s_btnPrev && !s_btnHoldFired && now - s_btnDownMs >= WIFI_RESET_HOLD_MS) {
    s_btnHoldFired = true;
    Serial.println("[ap] BOOT held — restoring default Wi-Fi settings");
    requestWifiReset();
  }
  applyWifiRequest();

  applyScanDuty();   // follows Geiger lock open/close

  bool wake = pressed || alerts > 0;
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
void requestApWake()        { s_reqWake = true; }
uint32_t buttonPresses()    { return s_btnPresses; }
void requestHidden(bool on) { s_reqHidden = on; }
void requestStealth(bool on) { s_reqStealth = on; }
bool requestWifi(const char* ssid, const char* pass) {
  if ((ssid && !validSsid(ssid)) || (pass && !validPass(pass))) {
    Serial.println("[ap] rejected Wi-Fi settings: SSID must be 1-32 chars, password empty or 8-63 printable chars");
    return false;
  }
  portENTER_CRITICAL(&s_wifiMux);
  if (!s_reqWifi) {   // start from the live values (or keep a still-pending change)
    memcpy(s_reqSsid, s_ssid, sizeof(s_reqSsid));
    memcpy(s_reqPass, s_pass, sizeof(s_reqPass));
  }
  if (ssid) strlcpy(s_reqSsid, ssid, sizeof(s_reqSsid));
  if (pass) strlcpy(s_reqPass, pass, sizeof(s_reqPass));
  s_reqWifi = true;
  portEXIT_CRITICAL(&s_wifiMux);
  return true;
}

void requestWifiReset()     { requestWifi(AP_SSID, AP_PASSWORD); }
void ssidCopy(char out[33]) {
  portENTER_CRITICAL(&s_wifiMux);
  memcpy(out, s_ssid, 33);
  portEXIT_CRITICAL(&s_wifiMux);
}
bool secured() {
  portENTER_CRITICAL(&s_wifiMux);
  bool r = strlen(s_pass) >= 8;
  portEXIT_CRITICAL(&s_wifiMux);
  return r;
}
bool eco()                  { return s_eco; }
bool hidden()               { return s_hidden; }
bool stealth()              { return s_stealth; }
bool apOn()                 { return s_apOn; }

uint32_t apIdleRemainingS() {
  if (!s_eco || !s_apOn) return 0;
  uint32_t idle = millis() - s_lastClientMs;
  return idle >= ECO_AP_IDLE_MS ? 0 : (ECO_AP_IDLE_MS - idle) / 1000;
}

}  // namespace Power
