// ---------------------------------------------------------------------------
// lora_radio.cpp — see lora_radio.h.
// ---------------------------------------------------------------------------
#include "board.h"
#if HAS_LORA
#include "lora_radio.h"
#include "config.h"
#include <Arduino.h>
#include <SPI.h>
#include <RadioLib.h>
#include <math.h>
#if defined(BOARD_TWATCH_S3)
#include "board_twatch_s3.h"
#endif

static SPIClass*  s_spi = nullptr;
static Module*    s_mod = nullptr;
static SX1262*    s_chip = nullptr;
static bool       s_online = false;
static LoraRadio::Settings s_set{};
static volatile bool s_irq = false;

enum Fem : uint8_t { FEM_NONE, FEM_GC1109, FEM_KCT8103L };
static Fem s_fem = FEM_NONE;

static void IRAM_ATTR onDio1() { s_irq = true; }

// ---------------------------------------------------------------------------
// Front end
// ---------------------------------------------------------------------------
static void femInit() {
#if defined(BOARD_HELTEC_V4)
  pinMode(VEXT_CTRL_PIN, OUTPUT);
  digitalWrite(VEXT_CTRL_PIN, LOW);           // Vext on
  pinMode(LORA_FEM_POWER, OUTPUT);
  digitalWrite(LORA_FEM_POWER, HIGH);         // FEM LDO on
  delay(5);                                   // boot path only: rail power-up
  // Detection (as Meshtastic does it): with the FEM powered, CSD reads HIGH
  // through the KCT8103L's internal pull-up and LOW on the GC1109.
  pinMode(LORA_FEM_CSD, INPUT);
  delay(1);
  s_fem = digitalRead(LORA_FEM_CSD) == HIGH ? FEM_KCT8103L : FEM_GC1109;
  pinMode(LORA_FEM_CSD, OUTPUT);
  digitalWrite(LORA_FEM_CSD, HIGH);           // chip enable
  if (s_fem == FEM_KCT8103L) {
    pinMode(LORA_KCT8103L_CTX, OUTPUT);
    digitalWrite(LORA_KCT8103L_CTX, LOW);     // RX through the LNA
  } else {
    pinMode(LORA_GC1109_CPS, OUTPUT);
    digitalWrite(LORA_GC1109_CPS, LOW);       // PA off while receiving
  }
#elif defined(BOARD_TWATCH_S3)
  TWatch::loraPower(true);
  s_fem = FEM_NONE;
#endif
}

static void femTx(bool tx) {
#if defined(BOARD_HELTEC_V4)
  if (s_fem == FEM_KCT8103L) digitalWrite(LORA_KCT8103L_CTX, tx ? HIGH : LOW);
  else                       digitalWrite(LORA_GC1109_CPS, tx ? HIGH : LOW);
#else
  (void)tx;
#endif
}

// TX gain of the front end at a given chip power (dB), from Meshtastic's
// measurements of the Heltec V4.
static int femGain(int chipDbm) {
#if defined(BOARD_HELTEC_V4)
  static const uint8_t gc1109[22]   = {11,11,11,11,11,11,11,11,11,11,11,11,11,11,11,11,10,10,9,9,8,7};
  static const uint8_t kct8103l[22] = {13,13,13,13,13,13,13,13,13,13,13,13,13,13,12,12,11,11,10,9,8,7};
  int i = chipDbm < 0 ? 0 : chipDbm > 21 ? 21 : chipDbm;
  return s_fem == FEM_KCT8103L ? kct8103l[i] : gc1109[i];
#else
  (void)chipDbm;
  return 0;
#endif
}

// ---------------------------------------------------------------------------
namespace LoraRadio {

int8_t chipDbmFor(int8_t outDbm) {
#if defined(BOARD_HELTEC_V4)
  // Highest chip setting whose output does not exceed the requested power.
  int best = -9;
  for (int p = -9; p <= LORA_MAX_CHIP_DBM; ++p)
    if (p + femGain(p) <= outDbm) best = p;
  return (int8_t)best;
#else
  return (int8_t)constrain(outDbm, -9, LORA_MAX_CHIP_DBM);
#endif
}

static bool configure(const Settings& s) {
  int16_t st = s_chip->setFrequency(s.freqMhz);
  if (st == RADIOLIB_ERR_NONE) st = s_chip->setBandwidth(s.bwKhz);
  if (st == RADIOLIB_ERR_NONE) st = s_chip->setSpreadingFactor(s.sf);
  if (st == RADIOLIB_ERR_NONE) st = s_chip->setCodingRate(s.cr);
  if (st == RADIOLIB_ERR_NONE) st = s_chip->setOutputPower(chipDbmFor(s.txDbm));
  if (st != RADIOLIB_ERR_NONE) {
    Serial.printf("[lora] invalid radio settings (RadioLib error %d)\n", st);
    return false;
  }
  return true;
}

bool begin(const Settings& s) {
  femInit();
  s_spi = new SPIClass(FSPI);
  s_spi->begin(LORA_SCK, LORA_MISO, LORA_MOSI, LORA_CS);
  s_mod  = new Module(LORA_CS, LORA_DIO1, LORA_RST, LORA_BUSY, *s_spi);
  s_chip = new SX1262(s_mod);
  // RNode-compatible modem: private sync word (0x1424), CRC on, explicit
  // header, 18-symbol preamble (RNode's minimum).
  int16_t st = s_chip->begin(s.freqMhz, s.bwKhz, s.sf, s.cr, RADIOLIB_SX126X_SYNC_WORD_PRIVATE,
                             chipDbmFor(s.txDbm), 18, LORA_TCXO_V, false);
  if (st != RADIOLIB_ERR_NONE) {
    Serial.printf("[lora] SX1262 init failed (RadioLib error %d) — radio off\n", st);
    return false;
  }
#if LORA_DIO2_RF_SWITCH
  s_chip->setDio2AsRfSwitch(true);
#endif
  s_chip->setCRC(2);
  s_chip->setRxBoostedGainMode(true);
  s_chip->setPacketReceivedAction(onDio1);
  s_set = s;
  s_online = true;
  s_irq = false;
  s_chip->startReceive();
  Serial.printf("[lora] SX1262 online: %.3f MHz, BW %.1f kHz, SF%u, CR4/%u, %d dBm (chip %d dBm), front end %s\n",
                s.freqMhz, s.bwKhz, s.sf, s.cr, s.txDbm, chipDbmFor(s.txDbm), frontEnd());
  return true;
}

bool apply(const Settings& s) {
  if (!s_online) return false;
  s_chip->standby();
  bool ok = configure(s);
  if (!ok) configure(s_set);        // restore the last good settings
  else s_set = s;
  s_irq = false;
  s_chip->startReceive();
  return ok;
}

bool online() { return s_online; }

const char* frontEnd() {
  switch (s_fem) {
    case FEM_GC1109:   return "GC1109";
    case FEM_KCT8103L: return "KCT8103L";
    default:           return "none";
  }
}

bool transmit(const uint8_t* data, size_t len) {
  if (!s_online || len == 0 || len > 255) return false;
  // Listen before talk: channel activity detection with random backoff.
  for (int attempt = 0; attempt < 4; ++attempt) {
    s_irq = false;
    int16_t cad = s_chip->scanChannel();
    if (cad == RADIOLIB_CHANNEL_FREE) break;
    vTaskDelay(pdMS_TO_TICKS(50 + random(250)));
  }
  femTx(true);
  int16_t st = s_chip->transmit(data, len);
  femTx(false);
  s_irq = false;                    // the TX-done interrupt is not a received packet
  s_chip->startReceive();
  if (st != RADIOLIB_ERR_NONE) {
    Serial.printf("[lora] transmit failed (RadioLib error %d)\n", st);
    return false;
  }
  return true;
}

bool available() { return s_online && s_irq; }

size_t read(uint8_t* buf, size_t max, float& rssi, float& snr) {
  if (!s_irq) return 0;
  s_irq = false;
  size_t len = s_chip->getPacketLength();
  int16_t st = s_chip->readData(buf, len > max ? max : len);
  rssi = s_chip->getRSSI();
  snr  = s_chip->getSNR();
  s_chip->startReceive();
  if (st != RADIOLIB_ERR_NONE) return 0;   // CRC error, etc.
  return len > max ? max : len;
}

uint32_t airtimeMs(size_t len) { return s_online ? (uint32_t)(s_chip->getTimeOnAir(len) / 1000) : 0; }

float bitrate() {
  // Same formula as RNode / Reticulum: SF * (4/CR) / (2^SF / BW)
  return s_set.sf * (4.0f / s_set.cr) / (powf(2, s_set.sf) / (s_set.bwKhz * 1000.0f));
}

}  // namespace LoraRadio
#endif  // HAS_LORA
