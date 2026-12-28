// ---------------------------------------------------------------------------
// watch_ui.cpp — see watch_ui.h. Immediate-mode UI: every frame is drawn into a
// 240x240 PSRAM sprite, buttons register their hit boxes while drawing, and a
// tap is matched against the boxes of the last frame.
// ---------------------------------------------------------------------------
#include "board.h"
#if HAS_TOUCH_UI
#include "watch_ui.h"
#include "config.h"
#include "persistence.h"
#include "fingerprinter.h"
#include "remote_id.h"
#include "battery.h"
#include "power.h"
#include "sd_logger.h"
#include "web_server.h"
#if HAS_LORA
#include "rns_node.h"
#endif
#include <Arduino.h>
#include <Preferences.h>
#include <math.h>
#define LGFX_USE_V1
#include <LovyanGFX.hpp>

// ===========================================================================
// Display + touch
// ===========================================================================
class WatchLgfx : public lgfx::LGFX_Device {
  lgfx::Panel_ST7789 _panel;
  lgfx::Bus_SPI      _bus;
  lgfx::Light_PWM    _light;
  lgfx::Touch_FT5x06 _touch;   // FT6336 is register compatible
public:
  WatchLgfx() {
    { auto c = _bus.config();
      c.spi_host = SPI3_HOST; c.spi_mode = 0; c.freq_write = 40000000; c.freq_read = 16000000;
      c.spi_3wire = false; c.use_lock = true; c.dma_channel = SPI_DMA_CH_AUTO;
      c.pin_sclk = TW_TFT_SCLK; c.pin_mosi = TW_TFT_MOSI; c.pin_miso = -1; c.pin_dc = TW_TFT_DC;
      _bus.config(c); _panel.setBus(&_bus); }
    { auto c = _panel.config();
      c.pin_cs = TW_TFT_CS; c.pin_rst = -1; c.pin_busy = -1;
      c.memory_width = 240; c.memory_height = 320; c.panel_width = 240; c.panel_height = 240;
      c.offset_x = 0; c.offset_y = 0; c.offset_rotation = 0;
      c.readable = false; c.invert = true; c.rgb_order = false; c.dlen_16bit = false; c.bus_shared = false;
      _panel.config(c); }
    { auto c = _light.config();
      c.pin_bl = TW_TFT_BL; c.invert = false; c.freq = 12000; c.pwm_channel = 7;
      _light.config(c); _panel.setLight(&_light); }
    { auto c = _touch.config();
      c.x_min = 0; c.x_max = 239; c.y_min = 0; c.y_max = 239;
      c.pin_int = TW_TOUCH_INT; c.pin_rst = -1; c.bus_shared = false; c.offset_rotation = 0;
      c.i2c_port = 1; c.i2c_addr = TW_TOUCH_ADDR; c.pin_sda = TW_TOUCH_SDA; c.pin_scl = TW_TOUCH_SCL; c.freq = 400000;
      _touch.config(c); _panel.setTouch(&_touch); }
    setPanel(&_panel);
  }
};

static WatchLgfx    s_lcd;
static LGFX_Sprite  s_spr(&s_lcd);
static bool         s_sprOk = false;

// ===========================================================================
// Colors (RGB565), matching the dashboard palette
// ===========================================================================
#define RGB(r, g, b) (uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3))
static const uint16_t C_BG = RGB(11, 14, 19), C_PANEL = RGB(19, 24, 32), C_PANEL2 = RGB(26, 33, 44),
                      C_LINE = RGB(37, 46, 59), C_TXT = RGB(230, 235, 242), C_DIM = RGB(138, 150, 168),
                      C_RED = RGB(255, 77, 94), C_AMBER = RGB(255, 179, 64), C_GREEN = RGB(53, 208, 127),
                      C_BLUE = RGB(77, 163, 255), C_VIOLET = RGB(177, 140, 255), C_CYAN = RGB(56, 214, 224),
                      C_PINK = RGB(255, 111, 181), C_DARKRED = RGB(70, 18, 24);

static uint16_t typeColor(DeviceType t) {
  if (Fingerprinter::isSurveillance(t)) return C_RED;
  if (Fingerprinter::isTracker(t)) return C_AMBER;
  if (t == DEV_DRONE_REMOTE_ID) return C_PINK;
  if (t == DEV_META_SMART_GLASSES) return C_VIOLET;
  if (t >= DEV_APPLE_AIRTAG && t <= DEV_APPLE_OTHER) return C_BLUE;
  return C_DIM;
}

static uint16_t rssiColor(int r) { return r > -55 ? C_RED : r > -70 ? C_AMBER : C_GREEN; }

// ===========================================================================
// Settings (NVS "watch")
// ===========================================================================
static uint8_t  s_bright = 160;
static uint8_t  s_timeoutIdx = 0;
static const uint16_t TIMEOUTS_S[] = { 60, 120, 300, 0 };   // screen off after; 0 = never
#define N_TIMEOUTS  (sizeof(TIMEOUTS_S) / sizeof(TIMEOUTS_S[0]))
#define DIM_AFTER_MS     30000UL   // backlight dims after this idle time
#define DIM_BRIGHTNESS   10
static bool     s_hapticOn = true;
static bool     s_flip = false;
static int16_t  s_tzMin = 0;
static volatile int16_t s_tzPending = INT16_MIN;
static volatile bool    s_reqWake = false;      // from other tasks (serial console)

static void loadPrefs() {
  Preferences p;
  if (!p.begin("watch", true)) return;
  s_bright = p.getUChar("bright", 160);
  s_timeoutIdx = min<uint8_t>(p.getUChar("tmo", 0), N_TIMEOUTS - 1);
  s_hapticOn = p.getBool("hap", true);
  s_flip = p.getBool("flip", false);
  s_tzMin = p.getShort("tz", 0);
  p.end();
}

static void savePrefs() {
  Preferences p;
  if (!p.begin("watch", false)) return;
  p.putUChar("bright", s_bright);
  p.putUChar("tmo", s_timeoutIdx);
  p.putBool("hap", s_hapticOn);
  p.putBool("flip", s_flip);
  p.putShort("tz", s_tzMin);
  p.end();
}

// ===========================================================================
// UI state
// ===========================================================================
enum Page : uint8_t { P_HOME, P_LIST, P_DRONES, P_LORA, P_SET, P_COUNT };
enum Overlay : uint8_t { O_NONE, O_DETAIL, O_GEIGER, O_DRONE, O_QR };
enum Filter : uint8_t { F_ALL, F_TRK, F_SURV, F_ALERT, F_TYPE };

enum Act : uint8_t {
  A_NONE, A_PAGE, A_FILTER, A_TYPE, A_ROW, A_BACK, A_IGNORE, A_TRACK, A_DRONE_ROW,
  A_MOVING, A_ECO, A_HAPTIC, A_LORA, A_ANNOUNCE, A_QR, A_BRIGHT, A_TIMEOUT, A_FLIP,
  A_WAKE_WIFI, A_RESET_WIFI, A_ALERT_TRACK, A_ALERT_DISMISS, A_GEIGER_VIBE
};
struct Btn { int16_t x, y, w, h; uint8_t act; int32_t arg; };

static Page     s_page = P_HOME;
static Overlay  s_ov = O_NONE;
static Filter   s_filter = F_ALL;
static DeviceType s_filterType = DEV_UNKNOWN;
static int16_t  s_scroll[P_COUNT];
static Btn      s_btns[40];
static uint8_t  s_nb = 0;

static bool     s_screenOn = true;
static bool     s_dim = false;          // backlight lowered after DIM_AFTER_MS idle
static uint32_t s_lastInput = 0;
static uint64_t s_selKey = 0;          // device detail / Geiger target
static uint64_t s_selDrone = 0;
static bool     s_geigerVibe = true;
static uint32_t s_resetArmMs = 0;      // Reset Wi-Fi: second tap within 3 s
static char     s_toast[48] = "";
static uint32_t s_toastUntil = 0;

struct AlertPop { bool on; uint64_t key; char line1[40]; char line2[40]; };
static AlertPop s_pop = {};
static uint8_t  s_buzzLeft = 0;
static uint32_t s_buzzNext = 0;

// ---- data snapshots (refreshed ~1/s while the screen is on) ----------------
struct Row {
  uint64_t key; DeviceType type; int8_t rssi; float ema; uint8_t buckets; bool fol, ign;
  uint32_t ageS, durM; char id[20]; char name[ADV_NAME_MAX];
};
static const int MAX_ROWS = 40;
static Row      s_rows[MAX_ROWS];
static int      s_nRows = 0, s_nMatch = 0;
static TypeCounts s_counts = {};
static uint16_t s_alerts = 0;
static DroneInfo* s_drones = nullptr;   // MAX_DRONES, PSRAM
static int      s_nDrones = 0;
static uint32_t s_lastSnap = 0;

static bool keepRow(const TrackedDevice& d, uint32_t now) {
  bool active = now - d.last_seen_ms <= ACTIVE_DEVICE_MS;
  switch (s_filter) {
    case F_ALERT: return d.is_following;
    case F_TRK:   return active && Fingerprinter::isTracker(d.type);
    case F_SURV:  return active && Fingerprinter::isSurveillance(d.type);
    case F_TYPE:  return active && d.type == s_filterType;
    default:      return active;
  }
}

static void takeSnapshot() {
  uint32_t now = millis();
  if (!Persistence::lock(pdMS_TO_TICKS(50))) return;
  s_counts = Persistence::counts(now);
  TrackedDevice* reg = Persistence::registry();
  // Keep the best MAX_ROWS (following first, then strongest) with an insertion pass.
  s_nRows = 0; s_nMatch = 0;
  uint16_t alerts = 0;
  for (size_t i = 0; i < MAX_TRACKED_DEVICES; ++i) {
    const TrackedDevice& d = reg[i];
    if (!d.key) continue;
    if (d.is_following) alerts++;
    if (!keepRow(d, now)) continue;
    s_nMatch++;
    float score = d.rssi_ema + (d.is_following ? 1000.f : 0.f) - (d.user_ignored ? 500.f : 0.f);
    int pos = s_nRows;
    while (pos > 0) {
      const Row& p = s_rows[pos - 1];
      float ps = p.ema + (p.fol ? 1000.f : 0.f) - (p.ign ? 500.f : 0.f);
      if (ps >= score) break;
      pos--;
    }
    if (pos >= MAX_ROWS) continue;
    int last = min(s_nRows, MAX_ROWS - 1);
    for (int k = last; k > pos; --k) s_rows[k] = s_rows[k - 1];
    Row& r = s_rows[pos];
    r.key = d.key; r.type = d.type; r.rssi = d.last_rssi; r.ema = d.rssi_ema;
    r.buckets = Persistence::bucketsSeen(d, now); r.fol = d.is_following; r.ign = d.user_ignored;
    r.ageS = (now - d.last_seen_ms) / 1000; r.durM = (d.last_seen_ms - d.first_seen_ms) / 60000;
    Persistence::displayId(d, r.id);
    strlcpy(r.name, d.name, sizeof(r.name));
    if (s_nRows < MAX_ROWS) s_nRows++;
  }
  s_alerts = alerts;
  if (s_drones) s_nDrones = RemoteId::snapshot(s_drones, MAX_DRONES);
  Persistence::unlock();
}

// ===========================================================================
// Drawing helpers
// ===========================================================================
static void addBtn(int x, int y, int w, int h, Act a, int32_t arg = 0) {
  if (s_nb < sizeof(s_btns) / sizeof(s_btns[0])) s_btns[s_nb++] = { (int16_t)x, (int16_t)y, (int16_t)w, (int16_t)h, (uint8_t)a, arg };
}

static void button(int x, int y, int w, int h, const char* label, Act a, int32_t arg = 0,
                   uint16_t bg = C_PANEL2, uint16_t fg = C_TXT) {
  s_spr.fillRoundRect(x, y, w, h, 8, bg);
  s_spr.drawRoundRect(x, y, w, h, 8, bg == C_PANEL2 ? C_LINE : bg);
  s_spr.setFont(&fonts::Font2);
  s_spr.setTextColor(fg);
  s_spr.setTextDatum(textdatum_t::middle_center);
  s_spr.drawString(label, x + w / 2, y + h / 2 + 1);
  addBtn(x, y, w, h, a, arg);
}

static void sw(int x, int y, bool on, Act a) {   // 44x24 switch
  s_spr.fillRoundRect(x, y, 44, 24, 12, on ? C_GREEN : C_LINE);
  s_spr.fillCircle(on ? x + 32 : x + 12, y + 12, 9, C_TXT);
  addBtn(x - 8, y - 6, 60, 36, a);
}

static void text(const char* s, int x, int y, uint16_t col, const lgfx::IFont* f = &fonts::Font2,
                 textdatum_t datum = textdatum_t::top_left) {
  s_spr.setFont(f);
  s_spr.setTextColor(col);
  s_spr.setTextDatum(datum);
  s_spr.drawString(s, x, y);
}

// Truncate to fit `w` pixels in the current font.
static void textFit(const char* s, int x, int y, int w, uint16_t col, const lgfx::IFont* f = &fonts::Font2) {
  s_spr.setFont(f);
  char buf[64];
  strlcpy(buf, s, sizeof(buf));
  size_t n = strlen(buf);
  while (n > 1 && s_spr.textWidth(buf) > w) { buf[--n] = 0; if (n > 2) { buf[n - 1] = '.'; } }
  text(buf, x, y, col, f);
}

static void fmtAgo(uint32_t s, char* out, size_t n) {
  if (s < 90) snprintf(out, n, "%lus", (unsigned long)s);
  else if (s < 5400) snprintf(out, n, "%lum", (unsigned long)(s / 60));
  else snprintf(out, n, "%.1fh", s / 3600.0f);
}

static void header(const char* title) {
  char b[24];
  uint32_t wc = SdLogger::wallClock();
  if (wc) {
    int32_t loc = (int32_t)wc + s_tzMin * 60;
    snprintf(b, sizeof(b), "%02ld:%02ld", (long)(loc / 3600 % 24), (long)(loc / 60 % 60));
  } else {
    uint32_t up = millis() / 1000;
    snprintf(b, sizeof(b), "up %luh%02lu", (unsigned long)(up / 3600), (unsigned long)(up / 60 % 60));
  }
  text(b, 6, 4, C_TXT, &fonts::Font2);
  if (title) text(title, 120, 4, C_DIM, &fonts::Font2, textdatum_t::top_center);
  int x = 234;
  if (Battery::present()) {
    snprintf(b, sizeof(b), "%u%%%s", Battery::percent(), Battery::charging() ? "+" : "");
    uint8_t p = Battery::percent();
    s_spr.setFont(&fonts::Font2);
    int w = s_spr.textWidth(b);
    text(b, x - w, 4, p < 15 ? C_RED : p < 35 ? C_AMBER : C_GREEN);
    x -= w + 6;
  }
#if HAS_LORA
  RnsNode::Summary rs = RnsNode::summary();
  s_spr.setFont(&fonts::Font0);
  text("LoRa", x - 24, 8, rs.online ? C_GREEN : C_DIM, &fonts::Font0);
  x -= 30;
#endif
  text("AP", x - 12, 8, Power::apOn() ? C_GREEN : C_DIM, &fonts::Font0);
  s_spr.drawFastHLine(0, 22, 240, C_LINE);
}

static void pageDots() {
  if (s_ov != O_NONE) return;
  for (int i = 0; i < P_COUNT; ++i)
    s_spr.fillCircle(120 + (i - 2) * 12, 234, i == s_page ? 3 : 2, i == s_page ? C_TXT : C_LINE);
}

// ===========================================================================
// Pages
// ===========================================================================
static void drawHome() {
  header(nullptr);
  // Alert banner
  if (s_alerts) {
    s_spr.fillRoundRect(4, 26, 232, 38, 10, C_RED);
    char b[40]; snprintf(b, sizeof(b), "%u FOLLOWING ALERT%s", s_alerts, s_alerts > 1 ? "S" : "");
    text(b, 120, 45, C_BG, &fonts::FreeSansBold9pt7b, textdatum_t::middle_center);
    addBtn(4, 26, 232, 38, A_FILTER, F_ALERT);
  } else {
    s_spr.fillRoundRect(4, 26, 232, 38, 10, C_PANEL);
    text(Persistence::movingMode() ? "No alerts - moving mode" : "No following alerts", 120, 45, C_GREEN,
         &fonts::Font2, textdatum_t::middle_center);
  }
  struct Chip { const char* n; uint16_t v; uint8_t act; int32_t arg; };
  Chip chips[9] = {
    { "AirTag",   s_counts.airtag,       A_TYPE, DEV_APPLE_AIRTAG },
    { "Find My",  s_counts.findmy,       A_TYPE, DEV_APPLE_FINDMY_ACCESSORY },
    { "SmartTag", s_counts.smarttag,     A_TYPE, DEV_SAMSUNG_SMARTTAG },
    { "Tile",     s_counts.tile,         A_TYPE, DEV_TILE_TRACKER },
    { "Drone",    (uint16_t)s_nDrones,   A_PAGE, P_DRONES },
    { "Meta",     s_counts.meta_glasses, A_TYPE, DEV_META_SMART_GLASSES },
    { "Axon",     s_counts.axon,         A_TYPE, DEV_AXON_DEVICE },
    { "Flock",    s_counts.flock,        A_TYPE, DEV_FLOCK_ALPR },
    { "Nearby",   s_counts.total,        A_FILTER, F_ALL },
  };
  for (int i = 0; i < 9; ++i) {
    int x = 4 + (i % 3) * 78, y = 70 + (i / 3) * 52;
    bool hot = chips[i].v && i != 8;
    s_spr.fillRoundRect(x, y, 76, 48, 9, C_PANEL);
    s_spr.drawRoundRect(x, y, 76, 48, 9, hot ? (i == 6 || i == 7 ? C_RED : i == 4 ? C_PINK : C_AMBER) : C_LINE);
    char v[8]; snprintf(v, sizeof(v), "%u", chips[i].v);
    text(v, x + 38, y + 18, hot ? C_AMBER : C_TXT, &fonts::Font4, textdatum_t::middle_center);
    text(chips[i].n, x + 38, y + 39, C_DIM, &fonts::Font0, textdatum_t::middle_center);
    addBtn(x, y, 76, 48, (Act)chips[i].act, chips[i].arg);
  }
  pageDots();
}

static const int LIST_TOP = 50, LIST_BOT = 226, ROW_H = 38;

static void clampScroll(Page p, int contentH, int viewH) {
  int maxS = max(0, contentH - viewH);
  s_scroll[p] = constrain(s_scroll[p], 0, maxS);
}

static void drawList() {
  header(nullptr);
  const char* tabs[4] = { "All", "Trackers", "Surv.", "Alerts" };
  int tw[4] = { 46, 72, 54, 56 }, x = 4;
  for (int i = 0; i < 4; ++i) {
    bool on = s_filter == i || (i == 0 && s_filter == F_TYPE);
    char lbl[24];
    if (i == 0 && s_filter == F_TYPE) strlcpy(lbl, Fingerprinter::shortLabel(s_filterType), sizeof(lbl));
    else strlcpy(lbl, tabs[i], sizeof(lbl));
    button(x, 25, tw[i], 22, lbl, A_FILTER, i, on ? C_BLUE : C_PANEL2, on ? C_BG : C_TXT);
    x += tw[i] + 4;
  }
  clampScroll(P_LIST, s_nRows * ROW_H + (s_nMatch > s_nRows ? 20 : 0), LIST_BOT - LIST_TOP);
  s_spr.setClipRect(0, LIST_TOP, 240, LIST_BOT - LIST_TOP);
  if (!s_nRows) {
    text(s_filter == F_ALERT ? "No following alerts" : "Nothing here right now", 120, 120, C_DIM,
         &fonts::Font2, textdatum_t::middle_center);
  }
  for (int i = 0; i < s_nRows; ++i) {
    int y = LIST_TOP + i * ROW_H - s_scroll[P_LIST];
    if (y + ROW_H < LIST_TOP || y > LIST_BOT) continue;
    const Row& r = s_rows[i];
    s_spr.fillRoundRect(4, y + 1, 232, ROW_H - 3, 8, r.fol ? C_DARKRED : C_PANEL);
    if (r.fol) s_spr.drawRoundRect(4, y + 1, 232, ROW_H - 3, 8, C_RED);
    s_spr.fillRect(4, y + 6, 3, ROW_H - 13, typeColor(r.type));
    char l1[64];
    snprintf(l1, sizeof(l1), "%s%s%s", Fingerprinter::shortLabel(r.type), r.name[0] ? " " : "", r.name);
    textFit(l1, 12, y + 4, 170, r.ign ? C_DIM : C_TXT);
    char rs[8]; snprintf(rs, sizeof(rs), "%d", r.rssi);
    text(rs, 230, y + 4, rssiColor(r.rssi), &fonts::Font2, textdatum_t::top_right);
    char l2[64], ago[8]; fmtAgo(r.ageS, ago, sizeof(ago));
    snprintf(l2, sizeof(l2), "%s  %u/6  %lum%s", r.id, r.buckets, (unsigned long)r.durM, r.fol ? "  FOLLOWING" : r.ign ? "  ignored" : "");
    textFit(l2, 12, y + 21, 216, r.fol ? C_RED : C_DIM, &fonts::Font0);
    if (y >= LIST_TOP - ROW_H / 2 && y + ROW_H / 2 <= LIST_BOT) addBtn(4, max(y, LIST_TOP), 232, ROW_H - 3, A_ROW, i);
  }
  if (s_nMatch > s_nRows) {
    char b[32]; snprintf(b, sizeof(b), "+%d more (strongest shown)", s_nMatch - s_nRows);
    text(b, 120, LIST_TOP + s_nRows * ROW_H - s_scroll[P_LIST] + 4, C_DIM, &fonts::Font0, textdatum_t::top_center);
  }
  s_spr.clearClipRect();
  pageDots();
}

static const Row* selRow() {
  for (int i = 0; i < s_nRows; ++i) if (s_rows[i].key == s_selKey) return &s_rows[i];
  return nullptr;
}

static void drawDetail() {
  header("Device");
  TrackedDevice d;
  bool have = false;
  if (Persistence::lock(pdMS_TO_TICKS(30))) {
    if (const TrackedDevice* p = Persistence::find(s_selKey)) { d = *p; have = true; }
    Persistence::unlock();
  }
  if (!have) {
    text("Device expired", 120, 110, C_DIM, &fonts::Font2, textdatum_t::middle_center);
    button(70, 190, 100, 34, "Back", A_BACK);
    return;
  }
  uint32_t now = millis();
  char id[20], b[80];
  Persistence::displayId(d, id);
  DetectionEvent ev{};
  memcpy(ev.mac, d.mac, 6); ev.type = d.type; ev.flags = d.flags; ev.company_id = d.company_id;
  text(Fingerprinter::shortLabel(d.type), 8, 28, typeColor(d.type), &fonts::FreeSansBold9pt7b);
  textFit(Fingerprinter::vendorFor(ev), 8, 50, 224, C_DIM);
  if (d.name[0]) textFit(d.name, 8, 66, 224, C_TXT);
  text(id, 8, d.name[0] ? 82 : 66, C_TXT);
  int y = d.name[0] ? 102 : 86;
  snprintf(b, sizeof(b), "RSSI %d  avg %.0f  (%d..%d)", d.last_rssi, d.rssi_ema, d.min_rssi, d.max_rssi);
  text(b, 8, y, rssiColor(d.last_rssi)); y += 17;
  snprintf(b, sizeof(b), "%u/6 buckets  %lu min  %lu pkts", Persistence::bucketsSeen(d, now),
           (unsigned long)((d.last_seen_ms - d.first_seen_ms) / 60000), (unsigned long)d.sighting_count);
  text(b, 8, y, C_DIM); y += 17;
  char ago[8]; fmtAgo((now - d.last_seen_ms) / 1000, ago, sizeof(ago));
  snprintf(b, sizeof(b), "last seen %s ago", ago);
  text(b, 8, y, C_DIM); y += 17;
  if (d.is_following) text("FOLLOWING ALERT", 8, y, C_RED, &fonts::FreeSansBold9pt7b);
  else if (d.user_ignored) text("Ignored (no alerts)", 8, y, C_DIM);
  button(4, 192, 64, 36, "Back", A_BACK);
  button(72, 192, 80, 36, "Track", A_TRACK, 0, C_CYAN, C_BG);
  button(156, 192, 80, 36, d.user_ignored ? "Unignore" : "Ignore", A_IGNORE, 0, C_PANEL2, C_AMBER);
}

// ---- Geiger ---------------------------------------------------------------
static int8_t   s_gHist[96];
static uint8_t  s_gHead = 0, s_gN = 0;
static uint32_t s_gLastSample = 0, s_gNextTick = 0;

static void drawGeiger() {
  TrackedDevice d; bool have = false;
  if (Persistence::lock(pdMS_TO_TICKS(30))) {
    if (const TrackedDevice* p = Persistence::find(s_selKey)) { d = *p; have = true; }
    Persistence::unlock();
  }
  uint32_t now = millis();
  s_spr.fillScreen(C_BG);
  if (!have) {
    text("Signal lost", 120, 100, C_DIM, &fonts::FreeSansBold9pt7b, textdatum_t::middle_center);
    button(70, 190, 100, 36, "Stop", A_BACK);
    return;
  }
  uint32_t age = now - d.last_seen_ms;
  float ema = d.rssi_ema;
  if (now - s_gLastSample >= 250) {
    s_gLastSample = now;
    s_gHist[s_gHead] = age < 5000 ? (int8_t)lroundf(ema) : 0;
    s_gHead = (s_gHead + 1) % 96; if (s_gN < 96) s_gN++;
  }
  // Header line
  char id[20]; Persistence::displayId(d, id);
  char t[48]; snprintf(t, sizeof(t), "%s %s", Fingerprinter::shortLabel(d.type), id);
  textFit(t, 6, 4, 228, C_CYAN);
  // Big number + meter
  float pct = constrain((ema + 100.f) / 60.f, 0.f, 1.f);
  uint16_t col = age > 5000 ? C_DIM : rssiColor((int)ema);
  s_spr.fillArc(120, 104, 78, 66, 135, 405, C_PANEL2);
  if (pct > 0.01f) s_spr.fillArc(120, 104, 78, 66, 135, 135 + pct * 270.f, col);
  char b[16]; snprintf(b, sizeof(b), "%d", (int)lroundf(ema));
  text(b, 120, 98, col, &fonts::Font7, textdatum_t::middle_center);
  const char* prox = age > 5000 ? "no signal" : ema > -50 ? "very close" : ema > -60 ? "close" : ema > -72 ? "nearby" : ema > -85 ? "far" : "very far";
  text(prox, 120, 138, C_TXT, &fonts::Font2, textdatum_t::middle_center);
  // History sparkline
  int gx = 8, gy = 152, gw = 224, gh = 32;
  s_spr.drawRect(gx, gy, gw, gh, C_LINE);
  for (int i = 1; i < s_gN; ++i) {
    int a = s_gHist[(s_gHead + 96 - s_gN + i - 1) % 96], c = s_gHist[(s_gHead + 96 - s_gN + i) % 96];
    if (!a || !c) continue;
    int x0 = gx + (i - 1) * gw / 96, x1 = gx + i * gw / 96;
    int y0 = gy + gh - 1 - constrain((a + 100) * gh / 60, 0, gh - 1);
    int y1 = gy + gh - 1 - constrain((c + 100) * gh / 60, 0, gh - 1);
    s_spr.drawLine(x0, y0, x1, y1, C_CYAN);
  }
  button(4, 192, 112, 36, "Stop", A_BACK);
  button(124, 192, 112, 36, s_geigerVibe ? "Vibrate on" : "Vibrate off", A_GEIGER_VIBE, 0,
         s_geigerVibe ? C_GREEN : C_PANEL2, s_geigerVibe ? C_BG : C_TXT);
  // Haptic ticks: faster as the signal gets stronger.
  if (s_geigerVibe && age < 5000 && (int32_t)(now - s_gNextTick) >= 0) {
    uint32_t iv = (uint32_t)(1500 - pct * 1380);   // 1.5 s far .. 120 ms close
    s_gNextTick = now + iv;
    TWatch::haptic(1);
  }
}

// ---- Drones ----------------------------------------------------------------
static void drawDrones() {
  header("Drones");
  if (!s_nDrones) {
    text("No Remote ID drones", 120, 110, C_DIM, &fonts::Font2, textdatum_t::middle_center);
    text("in range", 120, 128, C_DIM, &fonts::Font2, textdatum_t::middle_center);
    pageDots();
    return;
  }
  int top = 28;
  clampScroll(P_DRONES, s_nDrones * 44, LIST_BOT - top);
  s_spr.setClipRect(0, top, 240, LIST_BOT - top);
  uint32_t now = millis();
  for (int i = 0; i < s_nDrones; ++i) {
    const DroneInfo& d = s_drones[i];
    int y = top + i * 44 - s_scroll[P_DRONES];
    if (y + 44 < top || y > LIST_BOT) continue;
    s_spr.fillRoundRect(4, y + 1, 232, 40, 8, C_PANEL);
    s_spr.fillRect(4, y + 7, 3, 28, C_PINK);
    textFit(d.uas_id[0] ? d.uas_id : "(ID pending)", 12, y + 4, 200, C_TXT);
    char b[64], ago[8]; fmtAgo((now - d.last_ms) / 1000, ago, sizeof(ago));
    int k = 0;
    if (!isnan(d.height)) k += snprintf(b + k, sizeof(b) - k, "h %.0fm  ", d.height);
    if (!isnan(d.speed)) k += snprintf(b + k, sizeof(b) - k, "%.1fm/s  ", d.speed);
    snprintf(b + k, sizeof(b) - k, "%s%s", (d.lat || d.lon) ? "pos  " : "", ago);
    textFit(b, 12, y + 23, 216, C_DIM, &fonts::Font0);
    addBtn(4, max(y, top), 232, 40, A_DRONE_ROW, i);
  }
  s_spr.clearClipRect();
  pageDots();
}

static double distM(double la1, double lo1, double la2, double lo2) {
  const double r = M_PI / 180, dLa = (la2 - la1) * r, dLo = (lo2 - lo1) * r;
  double a = sin(dLa / 2) * sin(dLa / 2) + cos(la1 * r) * cos(la2 * r) * sin(dLo / 2) * sin(dLo / 2);
  return 6371000.0 * 2 * atan2(sqrt(a), sqrt(1 - a));
}

static void drawDrone() {
  header("Drone");
  const DroneInfo* d = nullptr;
  for (int i = 0; i < s_nDrones; ++i) if (s_drones[i].key == s_selDrone) d = &s_drones[i];
  if (!d) {
    text("Drone gone", 120, 110, C_DIM, &fonts::Font2, textdatum_t::middle_center);
    button(70, 190, 100, 34, "Back", A_BACK);
    return;
  }
  char b[64];
  textFit(d->uas_id[0] ? d->uas_id : "(ID pending)", 8, 28, 224, C_PINK, &fonts::FreeSansBold9pt7b);
  int y = 52;
  static const char* ST[] = { "undeclared", "on ground", "airborne", "EMERGENCY", "RID failure" };
  snprintf(b, sizeof(b), "Status: %s", d->status < 5 ? ST[d->status] : "?");
  text(b, 8, y, d->status == 3 ? C_RED : C_TXT); y += 18;
  if (d->lat || d->lon) { snprintf(b, sizeof(b), "At %.5f, %.5f", d->lat / 1e7, d->lon / 1e7); text(b, 8, y, C_TXT); y += 18; }
  b[0] = 0; int k = 0;
  if (!isnan(d->height)) k += snprintf(b + k, sizeof(b) - k, "Height %.0f m  ", d->height);
  if (!isnan(d->alt_geo)) k += snprintf(b + k, sizeof(b) - k, "Alt %.0f m", d->alt_geo);
  if (k) { text(b, 8, y, C_TXT); y += 18; }
  k = 0; b[0] = 0;
  if (!isnan(d->speed)) k += snprintf(b + k, sizeof(b) - k, "Speed %.1f m/s  ", d->speed);
  if (d->track <= 359) k += snprintf(b + k, sizeof(b) - k, "Hdg %u", d->track);
  if (k) { text(b, 8, y, C_TXT); y += 18; }
  if (d->op_lat || d->op_lon) {
    snprintf(b, sizeof(b), "Pilot %.5f, %.5f", d->op_lat / 1e7, d->op_lon / 1e7); text(b, 8, y, C_AMBER); y += 18;
    if (d->lat || d->lon) {
      snprintf(b, sizeof(b), "Pilot is %.0f m from drone", distM(d->lat / 1e7, d->lon / 1e7, d->op_lat / 1e7, d->op_lon / 1e7));
      text(b, 8, y, C_DIM); y += 18;
    }
  }
  if (d->operator_id[0]) { snprintf(b, sizeof(b), "Operator %s", d->operator_id); textFit(b, 8, y, 224, C_DIM); y += 18; }
  if (d->self_id[0]) { textFit(d->self_id, 8, y, 224, C_DIM); }
  button(70, 192, 100, 36, "Back", A_BACK);
}

// ---- LoRa --------------------------------------------------------------------
static void drawLora() {
  header("LoRa");
#if HAS_LORA
  RnsNode::Summary s = RnsNode::summary();
  char b[64];
  snprintf(b, sizeof(b), "%s  %.3f MHz SF%u %d dBm", !s.enabled ? "OFF" : s.online ? "Online" : "No radio",
           s.freqMhz, s.sf, s.txDbm);
  text(b, 8, 28, !s.enabled ? C_DIM : s.online ? C_GREEN : C_RED);
  textFit(s.name, 8, 46, 224, C_TXT, &fonts::FreeSansBold9pt7b);
  text("LXMF address", 8, 68, C_DIM, &fonts::Font0);
  char a1[17] = "", a2[17] = "";
  if (s.address[0]) { memcpy(a1, s.address, 16); memcpy(a2, s.address + 16, 16); }
  text(s.address[0] ? a1 : "starting...", 8, 78, C_CYAN, &fonts::Font2);
  text(a2, 8, 94, C_CYAN, &fonts::Font2);
  snprintf(b, sizeof(b), "RX %lu  TX %lu  ops %u  peers %u", (unsigned long)s.rx, (unsigned long)s.tx, s.operators, s.peers);
  text(b, 8, 114, C_TXT);
  if (s.lastRxAgoS != UINT32_MAX) {
    char ago[8]; fmtAgo(s.lastRxAgoS, ago, sizeof(ago));
    snprintf(b, sizeof(b), "last RX %s ago  %.0f dBm  %.1f dB", ago, s.lastRssi, s.lastSnr);
    text(b, 8, 132, C_DIM, &fonts::Font0);
  }
  if (s.lastMsg[0]) {
    snprintf(b, sizeof(b), "cmd: %s", s.lastMsg);
    textFit(b, 8, 146, 224, C_DIM, &fonts::Font0);
  }
  if (!s.operators) textFit("Authorize operators in the dashboard", 8, 160, 224, C_AMBER, &fonts::Font0);
  button(4, 178, 74, 40, "Announce", A_ANNOUNCE);
  button(83, 178, 74, 40, "QR code", A_QR);
  button(162, 178, 74, 40, s.enabled ? "Radio off" : "Radio on", A_LORA, 0, s.enabled ? C_PANEL2 : C_GREEN, s.enabled ? C_TXT : C_BG);
#endif
  pageDots();
}

static void drawQr() {
  s_spr.fillScreen(C_BG);
#if HAS_LORA
  RnsNode::Summary s = RnsNode::summary();
  s_spr.fillRoundRect(30, 8, 180, 180, 8, TFT_WHITE);
  if (s.address[0]) s_spr.qrcode(s.address, 40, 18, 160, 2);
  text("LXMF address (hex)", 120, 196, C_DIM, &fonts::Font0, textdatum_t::top_center);
#endif
  addBtn(0, 0, 240, 240, A_BACK);
  text("tap to close", 120, 212, C_DIM, &fonts::Font0, textdatum_t::top_center);
}

// ---- Settings ------------------------------------------------------------------
static void drawSettings() {
  header("Settings");
  int top = 26, rowH = 40;
  struct { const char* label; const char* sub; } rows[] = {
    { "Moving mode", "car / bus: stricter alerts" },
    { "Eco mode", "Wi-Fi off when idle" },
    { "Alert vibration", "buzz on new alerts / drones" },
#if HAS_LORA
    { "LoRa radio", "Reticulum RX/TX" },
#endif
    { "Brightness", nullptr },
    { "Screen off after", "dims after 30 s idle" },
    { "Wi-Fi", nullptr },
    { "Touch orientation", "if taps land in the wrong place" },
    { "Reset Wi-Fi", "back to the default name / password" },
  };
  int n = sizeof(rows) / sizeof(rows[0]);
  clampScroll(P_SET, n * rowH + 30, LIST_BOT - top);
  s_spr.setClipRect(0, top, 240, LIST_BOT - top);
  char b[48];
  for (int i = 0; i < n; ++i) {
    int y = top + i * rowH - s_scroll[P_SET];
    if (y + rowH < top || y > LIST_BOT) continue;
    s_spr.drawFastHLine(8, y + rowH - 1, 224, C_LINE);
    const char* label = rows[i].label;
    text(label, 8, y + 5, C_TXT);
    const char* sub = rows[i].sub;
    int ry = y + 8;
    if (!strcmp(label, "Moving mode")) sw(186, ry, Persistence::movingMode(), A_MOVING);
    else if (!strcmp(label, "Eco mode")) sw(186, ry, Power::eco(), A_ECO);
    else if (!strcmp(label, "Alert vibration")) sw(186, ry, s_hapticOn, A_HAPTIC);
#if HAS_LORA
    else if (!strcmp(label, "LoRa radio")) sw(186, ry, RnsNode::summary().enabled, A_LORA);
#endif
    else if (!strcmp(label, "Brightness")) {
      button(140, y + 4, 40, 30, "-", A_BRIGHT, -40);
      button(192, y + 4, 40, 30, "+", A_BRIGHT, 40);
      snprintf(b, sizeof(b), "%u%%", (unsigned)(s_bright * 100 / 255)); sub = b;
    } else if (!strcmp(label, "Screen off after")) {
      uint16_t t = TIMEOUTS_S[s_timeoutIdx];
      char v[12]; if (t) snprintf(v, sizeof(v), "%us", t); else strlcpy(v, "never", sizeof(v));
      button(162, y + 4, 70, 30, v, A_TIMEOUT);
    } else if (!strcmp(label, "Wi-Fi")) {
      char ssid[33]; Power::ssidCopy(ssid);
      snprintf(b, sizeof(b), "%s %s%s", ssid, Power::apOn() ? "(on)" : "(off)", Power::secured() ? "" : " open");
      sub = b;
      button(162, y + 4, 70, 30, "Wake", A_WAKE_WIFI);
    } else if (!strcmp(label, "Touch orientation")) {
      button(162, y + 4, 70, 30, "Flip", A_FLIP);
    } else if (!strcmp(label, "Reset Wi-Fi")) {
      bool armed = s_resetArmMs && millis() - s_resetArmMs < 3000;
      button(162, y + 4, 70, 30, armed ? "Sure?" : "Reset", A_RESET_WIFI, 0, armed ? C_RED : C_PANEL2, armed ? C_TXT : C_AMBER);
    }
    if (sub) textFit(sub, 8, y + 24, 150, C_DIM, &fonts::Font0);
  }
  int y = top + n * rowH - s_scroll[P_SET];
  snprintf(b, sizeof(b), "%s  fw %s %s", BOARD_LABEL, __DATE__, __TIME__);
  textFit(b, 8, y + 8, 224, C_DIM, &fonts::Font0);
  s_spr.clearClipRect();
  pageDots();
}

static void drawPopup() {
  s_spr.fillRoundRect(10, 40, 220, 160, 14, C_RED);
  text("FOLLOWING ALERT", 120, 62, C_BG, &fonts::FreeSansBold9pt7b, textdatum_t::middle_center);
  s_spr.setFont(&fonts::Font2);
  text(s_pop.line1, 120, 92, C_TXT, &fonts::Font2, textdatum_t::middle_center);
  text(s_pop.line2, 120, 112, C_TXT, &fonts::Font2, textdatum_t::middle_center);
  s_nb = 0;   // modal: only the popup's buttons are live
  button(20, 146, 96, 40, "Track", A_ALERT_TRACK, 0, C_BG, C_CYAN);
  button(124, 146, 96, 40, "Dismiss", A_ALERT_DISMISS, 0, C_BG, C_TXT);
}

static void render() {
  s_nb = 0;
  s_spr.fillScreen(C_BG);
  switch (s_ov) {
    case O_DETAIL: drawDetail(); break;
    case O_GEIGER: drawGeiger(); break;
    case O_DRONE:  drawDrone(); break;
    case O_QR:     drawQr(); break;
    default:
      switch (s_page) {
        case P_HOME:   drawHome(); break;
        case P_LIST:   drawList(); break;
        case P_DRONES: drawDrones(); break;
        case P_LORA:   drawLora(); break;
        case P_SET:    drawSettings(); break;
        default: break;
      }
  }
  if (s_toastUntil && millis() < s_toastUntil) {
    s_spr.fillRoundRect(16, 196, 208, 30, 10, C_PINK);
    text(s_toast, 120, 211, C_BG, &fonts::Font2, textdatum_t::middle_center);
  }
  if (s_pop.on) drawPopup();
  s_spr.pushSprite(0, 0);
}

// ===========================================================================
// Input
// ===========================================================================
static void openGeiger(uint64_t key) {
  s_selKey = key;
  s_ov = O_GEIGER;
  s_gN = 0; s_gHead = 0; s_gNextTick = 0;
  Persistence::setLockKey(key);   // full BLE scan duty + dashboard shows the same target
}

static void closeOverlay() {
  if (s_ov == O_GEIGER) { if (Persistence::lockKey() == s_selKey) Persistence::setLockKey(0); s_ov = O_DETAIL; }
  else s_ov = O_NONE;
}

static void toast(const char* t) { strlcpy(s_toast, t, sizeof(s_toast)); s_toastUntil = millis() + 3000; }

static void act(const Btn& b) {
  switch ((Act)b.act) {
    case A_PAGE:   s_page = (Page)b.arg; s_ov = O_NONE; break;
    case A_FILTER: s_filter = (Filter)b.arg; s_page = P_LIST; s_scroll[P_LIST] = 0; takeSnapshot(); break;
    case A_TYPE:   s_filter = F_TYPE; s_filterType = (DeviceType)b.arg; s_page = P_LIST; s_scroll[P_LIST] = 0; takeSnapshot(); break;
    case A_ROW:    if (b.arg < s_nRows) { s_selKey = s_rows[b.arg].key; s_ov = O_DETAIL; } break;
    case A_DRONE_ROW: if (b.arg < s_nDrones) { s_selDrone = s_drones[b.arg].key; s_ov = O_DRONE; } break;
    case A_BACK:   closeOverlay(); break;
    case A_TRACK:  openGeiger(s_selKey); break;
    case A_IGNORE: {
      bool ign = false;
      if (Persistence::lock(pdMS_TO_TICKS(50))) {
        if (const TrackedDevice* d = Persistence::find(s_selKey)) ign = d->user_ignored;
        Persistence::unlock();
      }
      Persistence::setIgnored(s_selKey, !ign);
      toast(ign ? "Un-ignored" : "Ignored: no alerts for it");
      break;
    }
    case A_GEIGER_VIBE: s_geigerVibe = !s_geigerVibe; break;
    case A_MOVING: Persistence::setMovingMode(!Persistence::movingMode()); break;
    case A_ECO:    Power::requestEco(!Power::eco()); break;
    case A_HAPTIC: s_hapticOn = !s_hapticOn; savePrefs(); if (s_hapticOn) TWatch::haptic(1); break;
#if HAS_LORA
    case A_LORA:     RnsNode::requestEnabled(!RnsNode::summary().enabled); break;
    case A_ANNOUNCE: RnsNode::requestAnnounce(); toast("Announcing"); break;
    case A_QR:       s_ov = O_QR; break;
#endif
    case A_BRIGHT:
      s_bright = (uint8_t)constrain((int)s_bright + b.arg, 20, 255);
      s_lcd.setBrightness(s_bright); savePrefs(); break;
    case A_TIMEOUT: s_timeoutIdx = (s_timeoutIdx + 1) % N_TIMEOUTS; savePrefs(); break;
    case A_FLIP:    s_flip = !s_flip; savePrefs(); toast(s_flip ? "Touch flipped" : "Touch normal"); break;
    case A_WAKE_WIFI: Power::requestApWake(); toast("Wi-Fi on"); break;
    case A_RESET_WIFI:
      if (s_resetArmMs && millis() - s_resetArmMs < 3000) { Power::requestWifiReset(); s_resetArmMs = 0; toast("Wi-Fi reset to defaults"); }
      else s_resetArmMs = millis();
      break;
    case A_ALERT_TRACK:   s_pop.on = false; s_buzzLeft = 0; openGeiger(s_pop.key); break;
    case A_ALERT_DISMISS: s_pop.on = false; s_buzzLeft = 0; break;
    default: break;
  }
}

static void tap(int x, int y) {
  for (int i = s_nb - 1; i >= 0; --i) {
    const Btn& b = s_btns[i];
    if (x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h) { act(b); return; }
  }
}

static void swipe(int dir) {          // dir +1 = finger moved left (next page)
  if (s_pop.on) return;
  if (s_ov != O_NONE) { if (dir < 0) closeOverlay(); return; }
  int p = (int)s_page + dir;
  if (p < 0 || p >= P_COUNT) return;
  s_page = (Page)p;
}

static bool scrollable() {
  return s_ov == O_NONE && !s_pop.on && (s_page == P_LIST || s_page == P_DRONES || s_page == P_SET);
}

struct TouchState { bool down; int sx, sy, lx, ly; int startScroll; bool drag; };
static TouchState s_t = {};

// Returns true if there was any touch activity.
static bool pollTouch() {
  int32_t x, y;
  bool touched = s_lcd.getTouch(&x, &y) > 0;
  if (touched && s_flip) { x = 239 - x; y = 239 - y; }
  if (touched) {
    if (!s_t.down) {
      s_t = { true, (int)x, (int)y, (int)x, (int)y, s_scroll[s_page], false };
    } else {
      s_t.lx = x; s_t.ly = y;
      int dx = s_t.lx - s_t.sx, dy = s_t.ly - s_t.sy;
      if (!s_t.drag && scrollable() && abs(dy) > 10 && abs(dy) > abs(dx)) s_t.drag = true;
      if (s_t.drag) s_scroll[s_page] = s_t.startScroll - dy;
    }
    return true;
  }
  if (s_t.down) {
    s_t.down = false;
    int dx = s_t.lx - s_t.sx, dy = s_t.ly - s_t.sy;
    if (s_t.drag) return true;
    if (abs(dx) > 50 && abs(dx) > 2 * abs(dy)) swipe(dx < 0 ? +1 : -1);
    else if (abs(dx) < 16 && abs(dy) < 16) tap(s_t.sx, s_t.sy);
    return true;
  }
  return false;
}

// ===========================================================================
// Screen power
// ===========================================================================
static void screenOn() {      // also undims
  if (s_screenOn) {
    if (s_dim) { s_dim = false; s_lcd.setBrightness(s_bright); }
    return;
  }
  s_dim = false;
  TWatch::displayPower(true);
  s_lcd.wakeup();
  s_lcd.setBrightness(s_bright);
  s_screenOn = true;
}

static void screenOff() {
  if (!s_screenOn) return;
  s_lcd.setBrightness(0);
  s_lcd.sleep();
  TWatch::displayPower(false);
  s_screenOn = false;
  s_dim = false;
  s_t.down = false;
}

// ===========================================================================
// Alerts / drone notifications
// ===========================================================================
struct SeenDrone { uint64_t key; uint32_t ms; };
static SeenDrone s_seenDrones[MAX_DRONES];

static void checkEvents(uint32_t now) {
  TrackedDevice d;
  while (Persistence::popNewAlert(d, ALERT_SCREEN)) {
    s_pop.on = true;
    s_pop.key = d.key;
    char id[20]; Persistence::displayId(d, id);
    snprintf(s_pop.line1, sizeof(s_pop.line1), "%s%s%.20s", Fingerprinter::shortLabel(d.type), d.name[0] ? " " : "", d.name);
    snprintf(s_pop.line2, sizeof(s_pop.line2), "%s  %d dBm", id, d.last_rssi);
    s_lastInput = now;
    screenOn();
    if (s_hapticOn) { s_buzzLeft = 3; s_buzzNext = now; }
  }
  for (int i = 0; i < s_nDrones; ++i) {
    const DroneInfo& dr = s_drones[i];
    if (now - dr.last_ms > 10000) continue;
    int slot = -1, oldest = 0;
    for (int k = 0; k < MAX_DRONES; ++k) {
      if (s_seenDrones[k].key == dr.key) { slot = k; break; }
      if (s_seenDrones[k].ms < s_seenDrones[oldest].ms) oldest = k;
    }
    if (slot >= 0) { s_seenDrones[slot].ms = now; continue; }
    s_seenDrones[oldest] = { dr.key, now };
    snprintf(s_toast, sizeof(s_toast), "Drone %.20s", dr.uas_id[0] ? dr.uas_id : "detected");
    s_toastUntil = now + 5000;
    s_lastInput = now;
    screenOn();
    if (s_hapticOn) TWatch::haptic(14);
  }
  if (s_buzzLeft && (int32_t)(now - s_buzzNext) >= 0) {
    TWatch::haptic(52);   // pulsing strong
    s_buzzLeft--;
    s_buzzNext = now + 900;
  }
}

// ===========================================================================
// Task
// ===========================================================================
static void uiTask(void*) {
  uint32_t lastFrame = 0, lastRtc = 0;
  uint32_t lastWall = SdLogger::wallClock();
  for (;;) {
    uint32_t now = millis();

    if (s_tzPending != INT16_MIN) { s_tzMin = s_tzPending; s_tzPending = INT16_MIN; savePrefs(); }

    // Keep the PCF8563 in step with the wall clock (from the phone or an LXMF message).
    uint32_t wc = SdLogger::wallClock();
    if (wc && (!lastWall || now - lastRtc >= 10UL * 60UL * 1000UL)) { TWatch::rtcWrite(wc); lastRtc = now; }
    lastWall = wc;

    if (s_reqWake) { s_reqWake = false; s_lastInput = now; screenOn(); }
    if (TWatch::pmuShortPress()) {
      s_lastInput = now;
      if (!s_screenOn || s_dim) screenOn();   // a press on a dark or dimmed screen only wakes it
      else if (s_pop.on) { s_pop.on = false; s_buzzLeft = 0; }
      else if (s_ov != O_NONE) { while (s_ov != O_NONE) closeOverlay(); }
      else s_page = P_HOME;
    }

    if (now - s_lastSnap >= (s_screenOn ? 1000u : 3000u)) { s_lastSnap = now; takeSnapshot(); }
    checkEvents(now);

    bool touched = pollTouch();
    if (touched) {
      if (!s_screenOn || s_dim) { screenOn(); s_t.down = false; s_t.drag = true; }   // waking touch isn't a tap
      s_lastInput = now;
    }

    uint16_t tmo = TIMEOUTS_S[s_timeoutIdx];
    bool hold = s_ov == O_GEIGER || s_pop.on;
    if (s_screenOn && tmo && !hold && now - s_lastInput > tmo * 1000UL) screenOff();
    else if (s_screenOn && !s_dim && !hold && now - s_lastInput > DIM_AFTER_MS) {
      s_dim = true;
      s_lcd.setBrightness(min<uint8_t>(s_bright, DIM_BRIGHTNESS));
    }

    if (s_screenOn && s_sprOk) {
      uint32_t period = (s_ov == O_GEIGER || s_t.drag) ? 40 : 100;
      if (now - lastFrame >= period || touched) { lastFrame = now; render(); }
    }
    vTaskDelay(pdMS_TO_TICKS(s_screenOn ? 15 : 60));
  }
}

namespace WatchUi {

void begin() {
  loadPrefs();
  s_drones = (DroneInfo*)heap_caps_calloc(MAX_DRONES, sizeof(DroneInfo), MALLOC_CAP_SPIRAM);
  s_lcd.init();
  s_lcd.setRotation(2);
  s_lcd.setBrightness(s_bright);
  s_lcd.fillScreen(C_BG);
  s_spr.setPsram(true);
  s_spr.setColorDepth(16);
  s_sprOk = s_spr.createSprite(240, 240) != nullptr;
  if (!s_sprOk) Serial.println("[watch] sprite allocation failed (PSRAM?) - UI disabled");
  s_lastInput = millis();
  xTaskCreatePinnedToCore(uiTask, "ui", 8192, nullptr, 1, nullptr, CORE_NET);
  Serial.println("[watch] touchscreen UI started");
}

void setTzOffsetMin(int16_t m) {
  if (m >= -14 * 60 && m <= 14 * 60 && m != s_tzMin) s_tzPending = m;
}

bool serialCommand(const char* line) {
  if (!strcmp(line, "touch flip")) { s_flip = !s_flip; savePrefs(); Serial.printf("[watch] touch %s\n", s_flip ? "flipped" : "normal"); return true; }
  if (!strcmp(line, "screen on"))  { s_reqWake = true; return true; }
  return false;
}

}  // namespace WatchUi
#endif  // HAS_TOUCH_UI
