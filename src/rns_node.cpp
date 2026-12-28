// ---------------------------------------------------------------------------
// rns_node.cpp — see rns_node.h.
// ---------------------------------------------------------------------------
#include "board.h"
#if HAS_LORA
#include "rns_node.h"
#include "config.h"
#include "lora_radio.h"
#include "lxmf.h"
#include "persistence.h"
#include "fingerprinter.h"
#include "remote_id.h"
#include "battery.h"
#include "power.h"
#include "sd_logger.h"
#include "ble_scanner.h"

#include <Arduino.h>
#include <Preferences.h>
#include <freertos/semphr.h>
#include <microReticulum.h>
#include <microStore/FileSystem.h>
#include <microStore/Adapters/LittleFSFileSystem.h>
#include <deque>
#include <string>
#include <math.h>

using RNS::Bytes;
namespace RT = RNS::Type;

// ===========================================================================
// State
// ===========================================================================
struct Operator {                 // persisted (NVS blob "ops")
  uint8_t  hash[16];
  uint8_t  pub[64];
  uint8_t  hasPub;
  uint8_t  notify;
  uint16_t reportMin;             // periodic status report, 0 = off
  char     name[24];
};

struct Peer {                     // recently heard lxmf.delivery announces
  uint8_t  hash[16];
  uint8_t  pub[64];
  char     name[24];
  float    rssi, snr;
  uint32_t lastMs;
};

struct Rejected {
  uint8_t  hash[16];
  char     name[24];
  uint32_t lastMs;
  uint32_t lastReplyMs;
};

struct OutMsg {
  Bytes       dest;               // operator lxmf.delivery hash
  std::string text;
  uint32_t    notBefore;
  bool        pathRequested;
};

enum ReqOp : uint8_t { R_ANNOUNCE, R_AUTH, R_NOTIFY, R_REPORT, R_TEST, R_RADIO, R_NAME, R_ANN_INT, R_ENABLED };
struct Req {
  ReqOp    op;
  bool     on;
  uint8_t  hash[16];
  bool     hasHash;
  float    f1, f2;
  int      i1, i2, i3;
  char     text[33];
};

static SemaphoreHandle_t s_mx = nullptr;          // guards everything the dashboard reads
static QueueHandle_t     s_reqQ = nullptr;

static Operator s_ops[RNS_MAX_OPERATORS];
static uint8_t  s_opCount = 0;
static uint32_t s_opLastReport[RNS_MAX_OPERATORS];
static Peer     s_peers[RNS_MAX_PEERS];
static uint8_t  s_peerCount = 0;
static Rejected s_rej[4];

static LoraRadio::Settings s_radio = { LORA_DEFAULT_FREQ_MHZ, LORA_DEFAULT_BW_KHZ, LORA_DEFAULT_SF,
                                       LORA_DEFAULT_CR, LORA_DEFAULT_TX_DBM };
static bool     s_enabled = true;
static char     s_name[33] = "";
static uint16_t s_announceMin = RNS_DEFAULT_ANNOUNCE_MIN;
static char     s_addrHex[33] = "";
static volatile uint32_t s_rx = 0, s_tx = 0, s_lastRxMs = 0, s_airtimeMs = 0, s_lastAnnounceMs = 0;
static volatile float    s_lastRssi = NAN, s_lastSnr = NAN;
static char     s_lastMsg[64] = "";
static char     s_status[48] = "starting";

// Node-task-only Reticulum objects.
static RNS::Reticulum   s_rns({RT::NONE});
static RNS::Interface   s_iface({RT::NONE});
static RNS::Identity    s_identity({RT::NONE});
static RNS::Destination s_dest({RT::NONE});
static std::deque<OutMsg> s_outbox;
static volatile uint32_t s_outboxCount = 0;   // for the dashboard (s_outbox is node-task only)
static uint32_t s_lastTxMs = 0;
static bool     s_announceDue = false;
static float    s_pktRssi = NAN, s_pktSnr = NAN;   // of the packet being processed

struct DroneSeen { uint64_t key; uint32_t ms; };
static DroneSeen s_droneSeen[MAX_DRONES];

// ===========================================================================
// Helpers
// ===========================================================================
static void lockMx()   { xSemaphoreTake(s_mx, portMAX_DELAY); }
static void unlockMx() { xSemaphoreGive(s_mx); }

static void toHex(const uint8_t* b, size_t n, char* out) {
  static const char* H = "0123456789abcdef";
  for (size_t i = 0; i < n; ++i) { out[2 * i] = H[b[i] >> 4]; out[2 * i + 1] = H[b[i] & 15]; }
  out[2 * n] = 0;
}

static bool fromHex(const char* s, uint8_t* out, size_t n) {
  if (!s) return false;
  char clean[64]; size_t k = 0;
  for (; *s && k < sizeof(clean) - 1; ++s) if (isxdigit((unsigned char)*s)) clean[k++] = *s;   // tolerate <>, spaces, colons
  clean[k] = 0;
  if (k != 2 * n) return false;
  for (size_t i = 0; i < n; ++i) {
    char b[3] = { clean[2 * i], clean[2 * i + 1], 0 };
    out[i] = (uint8_t)strtoul(b, nullptr, 16);
  }
  return true;
}

static int findOp(const uint8_t* hash) {
  for (int i = 0; i < s_opCount; ++i) if (!memcmp(s_ops[i].hash, hash, 16)) return i;
  return -1;
}

static int findPeer(const uint8_t* hash) {
  for (int i = 0; i < s_peerCount; ++i) if (!memcmp(s_peers[i].hash, hash, 16)) return i;
  return -1;
}

static void saveOps() {
  Preferences p;
  if (p.begin("rns", false)) { p.putBytes("ops", s_ops, sizeof(Operator) * s_opCount); p.end(); }
}

static void saveSettings() {
  Preferences p;
  if (!p.begin("rns", false)) return;
  p.putBytes("radio", &s_radio, sizeof(s_radio));
  p.putBool("en", s_enabled);
  p.putString("name", s_name);
  p.putUShort("annmin", s_announceMin);
  p.end();
}

static void loadSettings() {
  Preferences p;
  if (!p.begin("rns", true)) return;
  if (p.getBytesLength("radio") == sizeof(s_radio)) p.getBytes("radio", &s_radio, sizeof(s_radio));
  s_enabled = p.getBool("en", true);
  if (p.isKey("name")) p.getString("name", s_name, sizeof(s_name));
  s_announceMin = p.getUShort("annmin", RNS_DEFAULT_ANNOUNCE_MIN);
  size_t n = p.getBytesLength("ops");
  if (n && n % sizeof(Operator) == 0 && n <= sizeof(s_ops)) {
    p.getBytes("ops", s_ops, n);
    s_opCount = n / sizeof(Operator);
  }
  p.end();
}

static double wallTime() {
  uint32_t w = SdLogger::wallClock();
  return w ? (double)w + (millis() % 1000) / 1000.0 : 0.0;
}

static void setStatus(const char* s) { lockMx(); strlcpy(s_status, s, sizeof(s_status)); unlockMx(); }

// ===========================================================================
// LoRa interface (RNode-compatible framing)
//   byte 0: high nibble = random sequence, bit 0 = split flag
//   payloads over 254 bytes are sent as two frames with the same header
// ===========================================================================
class LoRaIface : public RNS::InterfaceImpl {
public:
  LoRaIface() : RNS::InterfaceImpl("LoRa") {
    _IN = true; _OUT = true;
    _HW_MTU = 508;
    _bitrate = 1200;
  }
  bool start() override { _online = LoraRadio::online(); _bitrate = (uint32_t)LoraRadio::bitrate(); return _online; }
  void stop() override { _online = false; }

  void loop() override {
    if (!_online || !LoraRadio::available()) return;
    uint8_t buf[256];
    float rssi, snr;
    size_t n = LoraRadio::read(buf, sizeof(buf), rssi, snr);
    if (n < 2) return;
    s_rx++; s_lastRxMs = millis(); s_lastRssi = rssi; s_lastSnr = snr;
    uint8_t hdr = buf[0];
    uint8_t seq = hdr >> 4;
    bool split = hdr & 0x01;
    if (split) {
      if (_seq == SEQ_UNSET || _seq != seq) {        // first half (or a new split after a lost half)
        _seq = seq;
        _buf.clear();
        _buf.append(buf + 1, n - 1);
        return;
      }
      _buf.append(buf + 1, n - 1);                    // second half
      _seq = SEQ_UNSET;
    } else {
      _seq = SEQ_UNSET;
      _buf.clear();
      _buf.append(buf + 1, n - 1);
    }
    if (s_iface) { s_iface.r_stat_rssi(rssi); s_iface.r_stat_snr(snr); }
    s_pktRssi = rssi; s_pktSnr = snr;
    handle_incoming(_buf);
  }

  bool send_outgoing(const Bytes& data) override {
    if (!_online) return false;
    uint8_t frame[256];
    uint8_t hdr = (uint8_t)(random(256) & 0xF0);
    bool ok = true;
    size_t len = data.size();
    if (len <= 254) {
      frame[0] = hdr;
      memcpy(frame + 1, data.data(), len);
      ok = LoraRadio::transmit(frame, len + 1);
      s_airtimeMs += LoraRadio::airtimeMs(len + 1);
    } else {
      hdr |= 0x01;
      frame[0] = hdr;
      memcpy(frame + 1, data.data(), 254);
      ok = LoraRadio::transmit(frame, 255);
      size_t rest = len - 254;
      frame[0] = hdr;
      memcpy(frame + 1, data.data() + 254, rest);
      ok = LoraRadio::transmit(frame, rest + 1) && ok;
      s_airtimeMs += LoraRadio::airtimeMs(255) + LoraRadio::airtimeMs(rest + 1);
    }
    if (ok) s_tx++;
    handle_outgoing(data);
    return ok;
  }

private:
  static constexpr uint8_t SEQ_UNSET = 0xFF;
  uint8_t _seq = SEQ_UNSET;
  Bytes   _buf;
};

// ===========================================================================
// Sending
// ===========================================================================
static void queueText(const uint8_t* destHash, const std::string& text, bool front = false) {
  // Split long text at line breaks into messages of at most RNS_MSG_MAX_CONTENT bytes.
  std::string rest = text;
  int parts = 0;
  while (!rest.empty() && parts < 4) {
    std::string chunk;
    if (rest.size() <= RNS_MSG_MAX_CONTENT) { chunk = rest; rest.clear(); }
    else {
      size_t cut = rest.rfind('\n', RNS_MSG_MAX_CONTENT);
      if (cut == std::string::npos || cut < RNS_MSG_MAX_CONTENT / 3) cut = RNS_MSG_MAX_CONTENT;
      chunk = rest.substr(0, cut);
      rest = rest.substr(cut + (cut < rest.size() && rest[cut] == '\n' ? 1 : 0));
    }
    if (s_outbox.size() >= RNS_OUTBOX_LEN) s_outbox.pop_front();   // drop the oldest
    OutMsg m{ Bytes(destHash, 16), chunk, 0, false };
    if (front) s_outbox.insert(s_outbox.begin() + std::min((size_t)parts, s_outbox.size()), m);
    else s_outbox.push_back(m);
    parts++;
  }
  s_outboxCount = s_outbox.size();
}

static bool sendNow(OutMsg& m) {
  int oi = findOp(m.dest.data());
  RNS::Identity id(false);
  if (oi >= 0 && s_ops[oi].hasPub) id.load_public_key(Bytes(s_ops[oi].pub, 64));
  else {
    RNS::Identity r = RNS::Identity::recall(m.dest);
    if (!r) { Serial.println("[rns] can't reply: the recipient's public key is unknown (no announce heard yet)"); return true; }
    id = r;
  }
  RNS::Destination out(id, RT::Destination::OUT, RT::Destination::SINGLE, "lxmf", "delivery");
  if (out.hash() != m.dest) { Serial.println("[rns] stored key does not match the operator address — message dropped"); return true; }

  // Multi-hop: ask for a path once and give it a few seconds before sending anyway.
  if (!RNS::Transport::has_path(m.dest) && !m.pathRequested) {
    RNS::Transport::request_path(m.dest);
    m.pathRequested = true;
    m.notBefore = millis() + 6000;
    return false;
  }
  Bytes data = Lxmf::packOpportunistic(s_identity, s_dest.hash(), m.dest, "", m.text, wallTime());
  RNS::Packet pkt(out, data);
  pkt.send();
  return true;
}

static void pumpOutbox() {
  if (s_outbox.empty() || !s_enabled || !LoraRadio::online()) return;
  uint32_t now = millis();
  if (now - s_lastTxMs < RNS_TX_GAP_MS) return;
  OutMsg& m = s_outbox.front();
  if (m.notBefore && (int32_t)(now - m.notBefore) < 0) return;
  bool done = true;
  try { done = sendNow(m); }
  catch (const std::exception& e) { Serial.printf("[rns] send failed: %s\n", e.what()); }
  if (done) { s_outbox.pop_front(); s_lastTxMs = now; s_outboxCount = s_outbox.size(); }
}

static void doAnnounce() {
  if (!s_enabled || !LoraRadio::online()) return;
  try {
    s_dest.announce(Lxmf::announceAppData(s_name));
    s_lastAnnounceMs = millis();
    Serial.printf("[rns] announced %s as \"%s\"\n", s_addrHex, s_name);
  } catch (const std::exception& e) { Serial.printf("[rns] announce failed: %s\n", e.what()); }
}

// ===========================================================================
// Device text helpers (take the registry lock)
// ===========================================================================
static void deviceLine(std::string& out, const TrackedDevice& d, uint32_t now) {
  char id[20], buf[120];
  Persistence::displayId(d, id);
  DetectionEvent ev{};
  memcpy(ev.mac, d.mac, 6); ev.type = d.type; ev.flags = d.flags; ev.company_id = d.company_id;
  snprintf(buf, sizeof(buf), "%s%s %s %ddBm %u/6b %lum%s%s\n",
           Fingerprinter::shortLabel(d.type),
           d.name[0] ? (std::string(" \"") + d.name + "\"").c_str() : "",
           id, d.last_rssi, Persistence::bucketsSeen(d, now),
           (unsigned long)((d.last_seen_ms - d.first_seen_ms) / 60000),
           d.is_following ? " FOLLOWING" : "", d.user_ignored ? " (ignored)" : "");
  out += buf;
}

static void normId(const char* in, char* out, size_t max) {
  size_t k = 0;
  for (; *in && k < max - 1; ++in) if (isalnum((unsigned char)*in)) out[k++] = toupper((unsigned char)*in);
  out[k] = 0;
}

// Devices whose display ID starts or ends with `frag` (colons/case ignored).
static size_t matchDevices(const char* frag, uint64_t* keys, size_t max) {
  char f[24], id[20], n[24];
  normId(frag, f, sizeof(f));
  size_t fl = strlen(f), found = 0;
  if (fl < 2) return 0;
  TrackedDevice* reg = Persistence::registry();
  for (size_t i = 0; i < MAX_TRACKED_DEVICES && found < max; ++i) {
    if (!reg[i].key) continue;
    Persistence::displayId(reg[i], id);
    normId(id, n, sizeof(n));
    size_t nl = strlen(n);
    if (nl >= fl && (!strncmp(n, f, fl) || !strcmp(n + nl - fl, f))) keys[found++] = reg[i].key;
  }
  return found;
}

typedef bool (*DevFilter)(const TrackedDevice&);
static std::string listDevices(DevFilter keep, size_t maxRows, const char* empty) {
  std::string out;
  uint32_t now = millis();
  Persistence::lock();
  TrackedDevice* reg = Persistence::registry();
  // Strongest first: simple selection without allocating.
  static uint16_t idx[MAX_TRACKED_DEVICES];
  size_t n = 0;
  for (size_t i = 0; i < MAX_TRACKED_DEVICES; ++i)
    if (reg[i].key && keep(reg[i])) idx[n++] = i;
  for (size_t a = 0; a < n && a < maxRows; ++a) {
    size_t best = a;
    for (size_t b = a + 1; b < n; ++b) if (reg[idx[b]].rssi_ema > reg[idx[best]].rssi_ema) best = b;
    std::swap(idx[a], idx[best]);
    deviceLine(out, reg[idx[a]], now);
  }
  if (n > maxRows) { char b[32]; snprintf(b, sizeof(b), "…and %u more\n", (unsigned)(n - maxRows)); out += b; }
  Persistence::unlock();
  return out.empty() ? std::string(empty) : out;
}

static bool fActive(const TrackedDevice& d)   { return millis() - d.last_seen_ms <= ACTIVE_DEVICE_MS; }
static bool fFollowing(const TrackedDevice& d){ return d.is_following; }
static bool fTracker(const TrackedDevice& d)  { return fActive(d) && Fingerprinter::isTracker(d.type); }
static bool fSurv(const TrackedDevice& d)     { return fActive(d) && Fingerprinter::isSurveillance(d.type); }

static std::string statusText() {
  uint32_t now = millis();
  Persistence::lock();
  TypeCounts c = Persistence::counts(now);
  uint16_t alerts = 0;
  TrackedDevice* reg = Persistence::registry();
  for (size_t i = 0; i < MAX_TRACKED_DEVICES; ++i) if (reg[i].key && reg[i].is_following) alerts++;
  uint16_t drones = RemoteId::count();
  Persistence::unlock();
  char b[260];
  uint32_t up = now / 1000;
  int len = snprintf(b, sizeof(b),
    "%s up %luh%02lum\nNearby %u · ALERTS %u\nAirTag %u FindMy %u SmartTag %u Tile %u\nFlock %u Axon %u Meta %u Drones %u\nMoving %s · Eco %s",
    BOARD_LABEL, (unsigned long)(up / 3600), (unsigned long)(up / 60 % 60), c.total, alerts,
    c.airtag, c.findmy, c.smarttag, c.tile, c.flock, c.axon, c.meta_glasses, drones,
    Persistence::movingMode() ? "on" : "off", Power::eco() ? "on" : "off");
  if (Battery::present() && len > 0 && len < (int)sizeof(b))
    snprintf(b + len, sizeof(b) - len, " · Batt %u%%", Battery::percent());
  return b;
}

static std::string dronesText() {
  static DroneInfo snap[MAX_DRONES];
  Persistence::lock();
  size_t n = RemoteId::snapshot(snap, MAX_DRONES);
  Persistence::unlock();
  if (!n) return "No Remote ID drones in range.";
  std::string out;
  uint32_t now = millis();
  for (size_t i = 0; i < n; ++i) {
    const DroneInfo& d = snap[i];
    char b[200];
    int k = snprintf(b, sizeof(b), "Drone %s", d.uas_id[0] ? d.uas_id : "(no ID yet)");
    if (d.lat || d.lon) k += snprintf(b + k, sizeof(b) - k, " @ %.5f,%.5f", d.lat / 1e7, d.lon / 1e7);
    if (!isnan(d.height)) k += snprintf(b + k, sizeof(b) - k, " h%.0fm", d.height);
    if (!isnan(d.speed)) k += snprintf(b + k, sizeof(b) - k, " %.1fm/s", d.speed);
    if (d.op_lat || d.op_lon) k += snprintf(b + k, sizeof(b) - k, " pilot %.5f,%.5f", d.op_lat / 1e7, d.op_lon / 1e7);
    snprintf(b + k, sizeof(b) - k, " (%lus ago)\n", (unsigned long)((now - d.last_ms) / 1000));
    out += b;
  }
  return out;
}

static std::string infoText(const char* frag) {
  uint64_t keys[4];
  uint32_t now = millis();
  std::string out;
  Persistence::lock();
  size_t n = matchDevices(frag, keys, 4);
  if (n == 1) {
    const TrackedDevice* d = Persistence::find(keys[0]);
    char id[20], b[260];
    Persistence::displayId(*d, id);
    DetectionEvent ev{};
    memcpy(ev.mac, d->mac, 6); ev.type = d->type; ev.flags = d->flags; ev.company_id = d->company_id;
    snprintf(b, sizeof(b), "%s · %s%s%s\n%s\nRSSI now %d, avg %.0f, min %d, max %d\nSeen in %u/6 buckets over %lu min, %lu packets, last %lus ago%s%s",
             Fingerprinter::shortLabel(d->type), Fingerprinter::vendorFor(ev),
             d->name[0] ? " · " : "", d->name, id, d->last_rssi, d->rssi_ema, d->min_rssi, d->max_rssi,
             Persistence::bucketsSeen(*d, now), (unsigned long)((d->last_seen_ms - d->first_seen_ms) / 60000),
             (unsigned long)d->sighting_count, (unsigned long)((now - d->last_seen_ms) / 1000),
             d->is_following ? "\nFOLLOWING ALERT" : "", d->user_ignored ? "\n(ignored)" : "");
    out = b;
  } else if (n > 1) {
    out = "Several devices match, be more specific:\n";
    for (size_t i = 0; i < n; ++i) if (const TrackedDevice* d = Persistence::find(keys[i])) deviceLine(out, *d, now);
  }
  Persistence::unlock();
  return n ? out : std::string("No device matches \"") + frag + "\".";
}

static std::string ignoreCmd(const char* frag, bool on) {
  uint64_t keys[4];
  Persistence::lock();
  size_t n = matchDevices(frag, keys, 4);
  Persistence::unlock();
  if (n == 0) return std::string("No device matches \"") + frag + "\".";
  if (n > 1) return "Several devices match; send more of the ID.";
  Persistence::setIgnored(keys[0], on);    // takes the lock itself
  return on ? "Ignored. It won't raise Following alerts." : "Un-ignored.";
}

// ===========================================================================
// Commands
// ===========================================================================
static const char* HELP =
  "Commands:\n"
  "status · alerts · trackers · surv · drones\n"
  "nearby [n] · info <id>\n"
  "ignore <id> · unignore <id>\n"
  "moving on|off · eco on|off\n"
#if BOARD_HAS_LED
  "stealth on|off (LED)\n"
#endif
  "notify on|off · report <min>|off\n"
  "ping · announce\n"
  "<id> = the end of a device ID, e.g. 22:33";

static std::string runCommand(int opIdx, std::string text) {
  // Normalize: trim, lower-case the verb.
  while (!text.empty() && isspace((unsigned char)text.back())) text.pop_back();
  size_t s = 0; while (s < text.size() && isspace((unsigned char)text[s])) s++;
  text = text.substr(s);
  std::string verb = text.substr(0, text.find(' '));
  for (auto& c : verb) c = tolower((unsigned char)c);
  std::string arg = text.size() > verb.size() ? text.substr(verb.size() + 1) : "";
  std::string argl = arg; for (auto& c : argl) c = tolower((unsigned char)c);
  bool on = argl == "on" || argl == "1" || argl == "yes";
  bool off = argl == "off" || argl == "0" || argl == "no";

  if (verb == "help" || verb == "?" || verb.empty()) return HELP;
  if (verb == "status") return statusText();
  if (verb == "alerts" || verb == "alert") return listDevices(fFollowing, 8, "No Following alerts.");
  if (verb == "trackers") return listDevices(fTracker, 8, "No trackers in range.");
  if (verb == "surv" || verb == "surveillance") return listDevices(fSurv, 8, "No surveillance devices in range.");
  if (verb == "drones" || verb == "drone") return dronesText();
  if (verb == "nearby" || verb == "list") {
    int n = arg.empty() ? 8 : constrain(atoi(arg.c_str()), 1, 15);
    return listDevices(fActive, n, "Nothing nearby.");
  }
  if (verb == "info" || verb == "find") return arg.empty() ? "Usage: info <id>" : infoText(arg.c_str());
  if (verb == "ignore")   return arg.empty() ? "Usage: ignore <id>" : ignoreCmd(arg.c_str(), true);
  if (verb == "unignore") return arg.empty() ? "Usage: unignore <id>" : ignoreCmd(arg.c_str(), false);
  if (verb == "moving") {
    if (!on && !off) return std::string("Moving mode is ") + (Persistence::movingMode() ? "on" : "off");
    Persistence::setMovingMode(on);
    return on ? "Moving mode on." : "Moving mode off.";
  }
  if (verb == "eco") {
    if (!on && !off) return std::string("Eco mode is ") + (Power::eco() ? "on" : "off");
    Power::requestEco(on);
    return on ? "Eco mode on." : "Eco mode off (Wi-Fi back on).";
  }
#if BOARD_HAS_LED
  if (verb == "stealth") {
    if (!on && !off) return std::string("Stealth mode is ") + (Power::stealth() ? "on (LED off)" : "off");
    Power::requestStealth(on);
    return on ? "Stealth mode on: status LED off." : "Stealth mode off: status LED on.";
  }
#endif
  if (verb == "notify") {
    if (!on && !off) return std::string("Notifications are ") + (s_ops[opIdx].notify ? "on" : "off");
    lockMx(); s_ops[opIdx].notify = on; unlockMx(); saveOps();
    return on ? "Notifications on: you'll get new alerts and drones." : "Notifications off.";
  }
  if (verb == "report") {
    int m = off ? 0 : constrain(atoi(arg.c_str()), 0, 1440);
    if (!off && m == 0) return "Usage: report <minutes> | report off";
    if (m && m < 5) m = 5;
    lockMx(); s_ops[opIdx].reportMin = m; unlockMx(); saveOps();
    s_opLastReport[opIdx] = millis();
    if (!m) return "Status reports off.";
    char b[64]; snprintf(b, sizeof(b), "Status report every %d min.", m); return b;
  }
  if (verb == "ping") {
    char b[80];
    if (isnan(s_pktRssi)) snprintf(b, sizeof(b), "pong");
    else snprintf(b, sizeof(b), "pong · your signal %.0f dBm, SNR %.1f dB", s_pktRssi, s_pktSnr);
    return b;
  }
  if (verb == "announce") { s_announceDue = true; return "Announcing."; }
  return "Unknown command. Send \"help\".";
}

static void noteRejected(const uint8_t* hash) {
  lockMx();
  int slot = 0;
  for (int i = 0; i < 4; ++i) {
    if (!memcmp(s_rej[i].hash, hash, 16)) { slot = i; break; }
    if (s_rej[i].lastMs < s_rej[slot].lastMs) slot = i;
  }
  if (memcmp(s_rej[slot].hash, hash, 16)) { memset(&s_rej[slot], 0, sizeof(Rejected)); memcpy(s_rej[slot].hash, hash, 16); }
  int pi = findPeer(hash);
  if (pi >= 0) strlcpy(s_rej[slot].name, s_peers[pi].name, sizeof(s_rej[slot].name));
  s_rej[slot].lastMs = millis();
  bool reply = millis() - s_rej[slot].lastReplyMs > 10UL * 60UL * 1000UL || !s_rej[slot].lastReplyMs;
  if (reply) s_rej[slot].lastReplyMs = millis();
  unlockMx();
  char hex[33]; toHex(hash, 16, hex);
  Serial.printf("[rns] message from unauthorized %s ignored (authorize it in the dashboard)\n", hex);
  if (reply)
    queueText(hash, "This BLE Fingerprinter does not accept commands from your address. "
                    "Ask its owner to authorize it in the dashboard (LoRa · Reticulum).");
}

static void handleLxmf(const Lxmf::Message& m) {
  const uint8_t* src = m.source.data();
  int oi = findOp(src);
  if (oi < 0) { noteRejected(src); return; }

  // Verify against the stored key; pick it up from an announce if we only had the hash.
  if (!s_ops[oi].hasPub) {
    RNS::Identity r = RNS::Identity::recall(m.source);
    if (r) { lockMx(); memcpy(s_ops[oi].pub, r.get_public_key().data(), 64); s_ops[oi].hasPub = 1; unlockMx(); saveOps(); }
  }
  RNS::Identity id(false);
  if (s_ops[oi].hasPub) id.load_public_key(Bytes(s_ops[oi].pub, 64));
  if (!s_ops[oi].hasPub || !Lxmf::verify(m, id)) {
    Serial.println("[rns] command signature invalid or sender key unknown — ignored");
    return;
  }
  if (!SdLogger::wallClock() && m.timestamp > 1.7e9) SdLogger::setWallClock((uint32_t)m.timestamp);

  lockMx(); strlcpy(s_lastMsg, m.content.c_str(), sizeof(s_lastMsg)); unlockMx();
  Serial.printf("[rns] command from %s: %s\n", s_ops[oi].name[0] ? s_ops[oi].name : "operator", m.content.c_str());
  queueText(src, runCommand(oi, m.content), /*front=*/true);
}

// Opportunistic: one encrypted packet to our lxmf.delivery destination.
static void onDeliveryPacket(const Bytes& data, const RNS::Packet& packet) {
  Lxmf::Message m;
  if (Lxmf::unpackOpportunistic(s_dest.hash(), data, m)) handleLxmf(m);
}

// Direct: the full message (with destination hash) over a link.
static void onLinkPacket(const Bytes& data, const RNS::Packet& packet) {
  try { const_cast<RNS::Packet&>(packet).prove(); } catch (...) {}   // delivery receipt for the sender
  if (data.size() <= 16 || data.left(16) != s_dest.hash()) return;
  Lxmf::Message m;
  if (Lxmf::unpackOpportunistic(s_dest.hash(), data.mid(16), m)) handleLxmf(m);
}

static void onLinkEstablished(RNS::Link& link) {
  link.set_packet_callback(onLinkPacket);
}

class LxmfAnnounceHandler : public RNS::AnnounceHandler {
public:
  LxmfAnnounceHandler() : RNS::AnnounceHandler("lxmf.delivery") {}
  void received_announce(const Bytes& destHash, const RNS::Identity& identity, const Bytes& appData) override {
    if (destHash.size() != 16 || !identity) return;
    std::string name = Lxmf::displayNameFromAppData(appData);
    lockMx();
    int i = findPeer(destHash.data());
    if (i < 0) {
      if (s_peerCount < RNS_MAX_PEERS) i = s_peerCount++;
      else { i = 0; for (int k = 1; k < s_peerCount; ++k) if (s_peers[k].lastMs < s_peers[i].lastMs) i = k; }
      memset(&s_peers[i], 0, sizeof(Peer));
      memcpy(s_peers[i].hash, destHash.data(), 16);
    }
    memcpy(s_peers[i].pub, identity.get_public_key().data(), 64);
    strlcpy(s_peers[i].name, name.c_str(), sizeof(s_peers[i].name));
    s_peers[i].rssi = s_pktRssi; s_peers[i].snr = s_pktSnr;
    s_peers[i].lastMs = millis();
    bool opChanged = false;
    int oi = findOp(destHash.data());
    if (oi >= 0) {                                  // keep operator key + name fresh
      memcpy(s_ops[oi].pub, s_peers[i].pub, 64);
      s_ops[oi].hasPub = 1;
      if (name.size()) strlcpy(s_ops[oi].name, name.c_str(), sizeof(s_ops[oi].name));
      opChanged = true;
    }
    unlockMx();
    if (opChanged) saveOps();
  }
};
static RNS::HAnnounceHandler s_announceHandler(new LxmfAnnounceHandler());

// ===========================================================================
// Notifications (data out)
// ===========================================================================
static void broadcastToNotify(const std::string& text) {
  for (int i = 0; i < s_opCount; ++i) if (s_ops[i].notify) queueText(s_ops[i].hash, text);
}

static void checkNotifications() {
  uint32_t now = millis();
  TrackedDevice d;
  while (Persistence::popNewAlert(d, ALERT_LORA)) {
    std::string t = "⚠ FOLLOWING ALERT\n";
    deviceLine(t, d, now);
    broadcastToNotify(t);
  }

  static uint32_t lastDroneCheck = 0;
  if (now - lastDroneCheck >= 5000) {
    lastDroneCheck = now;
    static DroneInfo snap[MAX_DRONES];
    Persistence::lock();
    size_t n = RemoteId::snapshot(snap, MAX_DRONES);
    Persistence::unlock();
    for (size_t i = 0; i < n; ++i) {
      if (now - snap[i].last_ms > 10000) continue;
      int slot = -1, oldest = 0;
      for (int k = 0; k < MAX_DRONES; ++k) {
        if (s_droneSeen[k].key == snap[i].key) { slot = k; break; }
        if (s_droneSeen[k].ms < s_droneSeen[oldest].ms) oldest = k;
      }
      if (slot >= 0 && now - s_droneSeen[slot].ms < RNS_NOTIFY_DRONE_MS) continue;
      if (slot < 0) slot = oldest;
      s_droneSeen[slot] = { snap[i].key, now ? now : 1 };
      char b[200];
      int k = snprintf(b, sizeof(b), "🛸 DRONE %s", snap[i].uas_id[0] ? snap[i].uas_id : "(ID pending)");
      if (snap[i].lat || snap[i].lon) k += snprintf(b + k, sizeof(b) - k, "\nat %.5f,%.5f", snap[i].lat / 1e7, snap[i].lon / 1e7);
      if (!isnan(snap[i].height)) k += snprintf(b + k, sizeof(b) - k, " h%.0fm", snap[i].height);
      if (snap[i].op_lat || snap[i].op_lon) snprintf(b + k, sizeof(b) - k, "\npilot %.5f,%.5f", snap[i].op_lat / 1e7, snap[i].op_lon / 1e7);
      broadcastToNotify(b);
    }
  }

  for (int i = 0; i < s_opCount; ++i) {
    uint16_t m = s_ops[i].reportMin;
    if (m && now - s_opLastReport[i] >= m * 60000UL) {
      s_opLastReport[i] = now;
      queueText(s_ops[i].hash, statusText());
    }
  }
}

// ===========================================================================
// Requests from other tasks
// ===========================================================================
static void applyReq(const Req& r) {
  switch (r.op) {
    case R_ANNOUNCE: s_announceDue = true; break;
    case R_AUTH: {
      if (!r.hasHash) break;
      lockMx();
      int oi = findOp(r.hash);
      if (r.on && oi < 0 && s_opCount < RNS_MAX_OPERATORS) {
        Operator& o = s_ops[s_opCount];
        memset(&o, 0, sizeof(o));
        memcpy(o.hash, r.hash, 16);
        o.notify = 1;
        int pi = findPeer(r.hash);
        if (pi >= 0) { memcpy(o.pub, s_peers[pi].pub, 64); o.hasPub = 1; strlcpy(o.name, s_peers[pi].name, sizeof(o.name)); }
        s_opLastReport[s_opCount] = millis();
        s_opCount++;
        for (auto& rj : s_rej) if (!memcmp(rj.hash, r.hash, 16)) memset(&rj, 0, sizeof(rj));
      } else if (!r.on && oi >= 0) {
        for (int k = oi; k < s_opCount - 1; ++k) { s_ops[k] = s_ops[k + 1]; s_opLastReport[k] = s_opLastReport[k + 1]; }
        s_opCount--;
      }
      int nowIdx = findOp(r.hash);
      bool needKey = nowIdx >= 0 && !s_ops[nowIdx].hasPub;
      unlockMx();
      saveOps();
      if (needKey) {                       // try what Reticulum remembers
        RNS::Identity id = RNS::Identity::recall(Bytes(r.hash, 16));
        if (id) { lockMx(); memcpy(s_ops[nowIdx].pub, id.get_public_key().data(), 64); s_ops[nowIdx].hasPub = 1; unlockMx(); saveOps(); }
        else RNS::Transport::request_path(Bytes(r.hash, 16));   // prompts the peer to re-announce
      }
      if (r.on && nowIdx >= 0)
        queueText(r.hash, "You are now authorized to control this BLE Fingerprinter. Send \"help\" for commands.");
      break;
    }
    case R_NOTIFY: {
      lockMx(); int oi = r.hasHash ? findOp(r.hash) : -1; if (oi >= 0) s_ops[oi].notify = r.on; unlockMx();
      saveOps(); break;
    }
    case R_REPORT: {
      lockMx(); int oi = r.hasHash ? findOp(r.hash) : -1; if (oi >= 0) { s_ops[oi].reportMin = r.i1; s_opLastReport[oi] = millis(); } unlockMx();
      saveOps(); break;
    }
    case R_TEST:
      if (r.hasHash) queueText(r.hash, "Test message from your BLE Fingerprinter.\n" + statusText());
      break;
    case R_RADIO: {
      LoraRadio::Settings ns = { r.f1, r.f2, (uint8_t)r.i1, (uint8_t)r.i2, (int8_t)r.i3 };
      bool valid = ns.freqMhz >= 150 && ns.freqMhz <= 960 && ns.sf >= 5 && ns.sf <= 12 &&
                   ns.cr >= 5 && ns.cr <= 8 && ns.txDbm >= -9 && ns.txDbm <= LORA_MAX_TX_DBM && ns.bwKhz >= 7;
      if (valid && (!LoraRadio::online() || LoraRadio::apply(ns))) {
        lockMx(); s_radio = ns; unlockMx(); saveSettings();
        if (s_iface) s_iface.bitrate((uint32_t)LoraRadio::bitrate());
        Serial.printf("[lora] retuned: %.3f MHz BW %.1f SF%u CR4/%u %d dBm\n", ns.freqMhz, ns.bwKhz, ns.sf, ns.cr, ns.txDbm);
      } else Serial.println("[lora] radio settings rejected");
      break;
    }
    case R_NAME:
      lockMx(); strlcpy(s_name, r.text[0] ? r.text : s_name, sizeof(s_name)); unlockMx();
      saveSettings(); s_announceDue = true; break;
    case R_ANN_INT:
      lockMx(); s_announceMin = r.i1; unlockMx(); saveSettings(); break;
    case R_ENABLED:
      lockMx(); s_enabled = r.on; unlockMx(); saveSettings();
      Serial.printf("[lora] radio %s\n", r.on ? "enabled" : "disabled (no RX or TX)");
      if (r.on) s_announceDue = true;
      break;
  }
}

// ===========================================================================
// Task
// ===========================================================================
static microStore::FileSystem* s_fs = nullptr;

// microReticulum builds its paths from "." ("./cache", "./transport_identity"),
// which the Arduino VFS rejects. This wrapper rewrites them to absolute paths
// and forwards everything else to the LittleFS adapter.
class AbsPathFs : public microStore::FileSystemImpl {
public:
  explicit AbsPathFs(microStore::FileSystem inner) : _in(inner) {}
  bool format() override { return _in.format(); }
  bool init(bool reformat = true) override { return _in.init(reformat); }
  void loop() override { _in.loop(); }
  microStore::File open(const char* p, microStore::File::Mode m, const bool c = false) override { return _in.open(fix(p).c_str(), m, c); }
  bool exists(const char* p) override { return _in.exists(fix(p).c_str()); }
  bool remove(const char* p) override { return _in.remove(fix(p).c_str()); }
  bool rename(const char* a, const char* b) override { return _in.rename(fix(a).c_str(), fix(b).c_str()); }
  bool mkdir(const char* p) override { return _in.mkdir(fix(p).c_str()); }
  bool rmdir(const char* p) override { return _in.rmdir(fix(p).c_str()); }
  size_t size(const char* p) override { return _in.size(fix(p).c_str()); }
  bool isDirectory(const char* p) override { return _in.isDirectory(fix(p).c_str()); }
  std::list<std::string> listDirectory(const char* p, Callbacks::DirectoryListing cb = nullptr) override {
    return _in.listDirectory(fix(p).c_str(), cb);
  }
  size_t storageSize() override { return _in.storageSize(); }
  size_t storageAvailable() override { return _in.storageAvailable(); }
private:
  static std::string fix(const char* p) {
    if (!p || !*p || !strcmp(p, ".")) return "/";
    if (p[0] == '.' && p[1] == '/') return std::string(p + 1);
    if (p[0] != '/') return std::string("/") + p;
    return p;
  }
  microStore::FileSystem _in;
};

static bool setupReticulum() {
  try {
    static microStore::Adapters::LittleFSFileSystem littlefs("/littlefs");
    static microStore::FileSystem fs(new AbsPathFs(littlefs));
    s_fs = &fs;
    // init(false): skip microStore's write self-test, which uses a "./" path the VFS rejects and
    // would then reformat on every boot. LittleFS.begin() still formats an unmountable partition.
    if (!s_fs->init(false)) Serial.println("[rns] LittleFS mount failed — identities heard won't persist");
    RNS::Utilities::OS::register_filesystem(*s_fs);

    s_iface = new LoRaIface();
    s_iface.mode(RT::Interface::MODE_GATEWAY);
    RNS::Transport::register_interface(s_iface);
    s_iface.start();

    s_rns = RNS::Reticulum();
    s_rns.transport_enabled(false);        // an endpoint, not a transport node
    s_rns.start();

    // Identity: created once, kept in NVS.
    Preferences p;
    Bytes prv;
    if (p.begin("rns", true)) {
      uint8_t k[64];
      if (p.getBytes("prv", k, 64) == 64) prv = Bytes(k, 64);
      p.end();
    }
    if (prv.size() == 64) {
      s_identity = RNS::Identity(false);
      s_identity.load_private_key(prv);
    } else {
      s_identity = RNS::Identity();
      Bytes k = s_identity.get_private_key();
      if (p.begin("rns", false)) { p.putBytes("prv", k.data(), k.size()); p.end(); }
      Serial.println("[rns] created a new Reticulum identity");
    }

    s_dest = RNS::Destination(s_identity, RT::Destination::IN, RT::Destination::SINGLE, "lxmf", "delivery");
    s_dest.set_packet_callback(onDeliveryPacket);
    s_dest.set_link_established_callback(onLinkEstablished);
    s_dest.set_proof_strategy(RT::Destination::PROVE_ALL);
    RNS::Transport::register_announce_handler(s_announceHandler);

    lockMx();
    toHex(s_dest.hash().data(), 16, s_addrHex);
    if (!s_name[0]) snprintf(s_name, sizeof(s_name), RNS_DISPLAY_NAME_PREFIX " %.4s", s_addrHex);
    unlockMx();
    Serial.printf("[rns] LXMF address <%s> \"%s\"\n", s_addrHex, s_name);
    return true;
  } catch (const std::exception& e) {
    Serial.printf("[rns] Reticulum setup failed: %s\n", e.what());
    return false;
  }
}

static void rnsTask(void*) {
  bool radioOk = LoraRadio::begin(s_radio);
  if (!radioOk) setStatus("radio init failed");
  bool rnsOk = setupReticulum();
  setStatus(!rnsOk ? "Reticulum failed" : !radioOk ? "radio init failed" : s_enabled ? "online" : "radio off");
  uint32_t boot = millis();
  bool firstAnnounce = true;

  for (;;) {
    Req r;
    while (xQueueReceive(s_reqQ, &r, 0) == pdTRUE) {
      try { applyReq(r); }
      catch (const std::exception& e) { Serial.printf("[rns] request failed: %s\n", e.what()); }
    }
    if (rnsOk) {
      if (s_enabled && radioOk) {
        try { s_rns.loop(); }
        catch (const std::exception& e) { Serial.printf("[rns] loop: %s\n", e.what()); }
      } else {
        while (LoraRadio::available()) { uint8_t b[256]; float a, c; LoraRadio::read(b, sizeof(b), a, c); }   // discard
      }
      uint32_t now = millis();
      if (firstAnnounce && now - boot >= RNS_ANNOUNCE_FIRST_MS) { firstAnnounce = false; s_announceDue = true; }
      if (s_announceMin && !firstAnnounce && now - s_lastAnnounceMs >= s_announceMin * 60000UL) s_announceDue = true;
      if (s_announceDue && s_enabled) { s_announceDue = false; doAnnounce(); }
      checkNotifications();
      pumpOutbox();
      setStatus(!radioOk ? "radio init failed" : s_enabled ? "online" : "radio off");
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
}

// ===========================================================================
// Public API
// ===========================================================================
namespace RnsNode {

void begin() {
  s_mx = xSemaphoreCreateMutex();
  s_reqQ = xQueueCreate(8, sizeof(Req));
  loadSettings();
  for (int i = 0; i < s_opCount; ++i) s_opLastReport[i] = millis();
  xTaskCreatePinnedToCore(rnsTask, "rns", RNS_TASK_STACK, nullptr, 1, nullptr, CORE_NET);
}

static void post(Req r) { if (s_reqQ) xQueueSend(s_reqQ, &r, 0); }
static Req mk(ReqOp op, const char* hashHex = nullptr) {
  Req r{}; r.op = op;
  if (hashHex) r.hasHash = fromHex(hashHex, r.hash, 16);
  return r;
}

void requestAnnounce()                          { post(mk(R_ANNOUNCE)); }
void requestAuthorize(const char* h, bool on)   { Req r = mk(R_AUTH, h); r.on = on; post(r); }
void requestNotify(const char* h, bool on)      { Req r = mk(R_NOTIFY, h); r.on = on; post(r); }
void requestReport(const char* h, uint16_t m)   { Req r = mk(R_REPORT, h); r.i1 = m; post(r); }
void requestTest(const char* h)                 { post(mk(R_TEST, h)); }
void requestRadio(float f, float bw, int sf, int cr, int tx) {
  Req r = mk(R_RADIO); r.f1 = f; r.f2 = bw; r.i1 = sf; r.i2 = cr; r.i3 = tx; post(r);
}
void requestName(const char* n)                 { Req r = mk(R_NAME); strlcpy(r.text, n ? n : "", sizeof(r.text)); post(r); }
void requestAnnounceInterval(uint16_t m)        { Req r = mk(R_ANN_INT); r.i1 = m; post(r); }
void requestEnabled(bool on)                    { Req r = mk(R_ENABLED); r.on = on; post(r); }

bool serialCommand(const char* line) {
  if (strncmp(line, "rns", 3) != 0 || (line[3] && line[3] != ' ')) return false;
  const char* a = line[3] ? line + 4 : "";
  if (!strcmp(a, "announce")) { requestAnnounce(); Serial.println("[rns] announce queued"); return true; }
  if (!strncmp(a, "op add ", 7)) { requestAuthorize(a + 7, true); Serial.println("[rns] operator add queued"); return true; }
  if (!strncmp(a, "op del ", 7)) { requestAuthorize(a + 7, false); Serial.println("[rns] operator remove queued"); return true; }
  Summary s = summary();
  Serial.printf("[rns] %s · <%s> \"%s\" · %.3f MHz SF%u %d dBm · FE %s · rx %lu tx %lu · operators %u · peers %u\n",
                s.enabled ? (s.online ? "online" : "radio offline") : "disabled", s.address, s.name,
                s.freqMhz, s.sf, s.txDbm, LoraRadio::frontEnd(), (unsigned long)s.rx, (unsigned long)s.tx,
                s.operators, s.peers);
  return true;
}

Summary summary() {
  Summary s{};
  if (!s_mx) return s;
  lockMx();
  s.enabled = s_enabled;
  s.online = LoraRadio::online() && s_enabled;
  strlcpy(s.address, s_addrHex, sizeof(s.address));
  strlcpy(s.name, s_name, sizeof(s.name));
  s.freqMhz = s_radio.freqMhz; s.sf = s_radio.sf; s.txDbm = s_radio.txDbm;
  s.operators = s_opCount; s.peers = s_peerCount;
  s.rx = s_rx; s.tx = s_tx; s.lastRssi = s_lastRssi; s.lastSnr = s_lastSnr;
  s.lastRxAgoS = s_lastRxMs ? (millis() - s_lastRxMs) / 1000 : UINT32_MAX;
  strlcpy(s.lastMsg, s_lastMsg, sizeof(s.lastMsg));
  unlockMx();
  return s;
}

void toJson(JsonObject o) {
  if (!s_mx || xSemaphoreTake(s_mx, pdMS_TO_TICKS(20)) != pdTRUE) return;
  uint32_t now = millis();
  char hex[33];
  o["st"]      = s_status;
  o["en"]      = s_enabled;
  o["addr"]    = s_addrHex;
  o["name"]    = s_name;
  o["fe"]      = LoraRadio::frontEnd();
  o["freq"]    = s_radio.freqMhz;
  o["bw"]      = s_radio.bwKhz;
  o["sf"]      = s_radio.sf;
  o["cr"]      = s_radio.cr;
  o["tx"]      = s_radio.txDbm;
  o["txmax"]   = LORA_MAX_TX_DBM;
  o["chip"]    = LoraRadio::chipDbmFor(s_radio.txDbm);
  o["ann_min"] = s_announceMin;
  if (s_lastAnnounceMs) o["ann_ago"] = (now - s_lastAnnounceMs) / 1000;
  o["rx"]      = s_rx;
  o["txc"]     = s_tx;
  o["air_s"]   = s_airtimeMs / 1000;
  if (s_lastRxMs) { o["rx_ago"] = (now - s_lastRxMs) / 1000; o["rssi"] = s_lastRssi; o["snr"] = s_lastSnr; }
  o["outbox"]  = s_outboxCount;
  JsonArray ops = o["ops"].to<JsonArray>();
  for (int i = 0; i < s_opCount; ++i) {
    JsonObject x = ops.add<JsonObject>();
    toHex(s_ops[i].hash, 16, hex);
    x["h"] = hex;
    if (s_ops[i].name[0]) x["n"] = s_ops[i].name;
    x["notify"] = (bool)s_ops[i].notify;
    x["rep"] = s_ops[i].reportMin;
    x["key"] = (bool)s_ops[i].hasPub;
  }
  JsonArray peers = o["peers"].to<JsonArray>();
  for (int i = 0; i < s_peerCount; ++i) {
    if (findOp(s_peers[i].hash) >= 0) continue;
    JsonObject x = peers.add<JsonObject>();
    toHex(s_peers[i].hash, 16, hex);
    x["h"] = hex;
    if (s_peers[i].name[0]) x["n"] = s_peers[i].name;
    x["ago"] = (now - s_peers[i].lastMs) / 1000;
    if (!isnan(s_peers[i].rssi)) x["rssi"] = s_peers[i].rssi;
  }
  JsonArray rej = o["rej"].to<JsonArray>();
  for (auto& r : s_rej) {
    if (!r.lastMs || findOp(r.hash) >= 0) continue;
    JsonObject x = rej.add<JsonObject>();
    toHex(r.hash, 16, hex);
    x["h"] = hex;
    if (r.name[0]) x["n"] = r.name;
    x["ago"] = (now - r.lastMs) / 1000;
  }
  xSemaphoreGive(s_mx);
}

}  // namespace RnsNode
#endif  // HAS_LORA
