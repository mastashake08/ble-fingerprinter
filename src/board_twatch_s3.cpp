// ---------------------------------------------------------------------------
// board_twatch_s3.cpp — AXP2101 power rails + fuel gauge, DRV2605 haptic and
// PCF8563 RTC for the LilyGo T-Watch S3. All of them sit on the shared sensor
// I2C bus (Wire, SDA 10 / SCL 11), so every access takes s_i2c.
// ---------------------------------------------------------------------------
#include "board.h"
#if defined(BOARD_TWATCH_S3)
#include <Arduino.h>
#include <Wire.h>
#include <freertos/semphr.h>
#define XPOWERS_CHIP_AXP2101
#include <XPowersLib.h>
#include "sd_logger.h"

static XPowersAXP2101   s_pmu;
static bool             s_pmuOk = false;
static bool             s_hapticOk = false;
static SemaphoreHandle_t s_i2c = nullptr;
static volatile bool    s_pmuIrq = false;

static constexpr uint8_t DRV2605_ADDR = 0x5A;
static constexpr uint8_t PCF8563_ADDR = 0x51;

static void IRAM_ATTR onPmuIrq() { s_pmuIrq = true; }

static bool i2cLock()   { return s_i2c && xSemaphoreTake(s_i2c, pdMS_TO_TICKS(200)) == pdTRUE; }
static void i2cUnlock() { xSemaphoreGive(s_i2c); }

static bool wr(uint8_t addr, uint8_t reg, uint8_t val) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  Wire.write(val);
  return Wire.endTransmission() == 0;
}

static bool rd(uint8_t addr, uint8_t reg, uint8_t* out, size_t n) {
  Wire.beginTransmission(addr);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(addr, (uint8_t)n) != n) return false;
  for (size_t i = 0; i < n; ++i) out[i] = Wire.read();
  return true;
}

// ---- DRV2605 (ERM motor, internal trigger, library 1) ------------------------
static void hapticInit() {
  uint8_t st;
  if (!rd(DRV2605_ADDR, 0x00, &st, 1)) { Serial.println("[watch] DRV2605 haptic not found"); return; }
  wr(DRV2605_ADDR, 0x01, 0x00);   // MODE: out of standby, internal trigger
  wr(DRV2605_ADDR, 0x02, 0x00);   // RTP input
  wr(DRV2605_ADDR, 0x04, 0x01);   // waveform sequence
  wr(DRV2605_ADDR, 0x05, 0x00);
  wr(DRV2605_ADDR, 0x0D, 0x00);   // overdrive / sustain / brake offsets
  wr(DRV2605_ADDR, 0x0E, 0x00);
  wr(DRV2605_ADDR, 0x0F, 0x00);
  wr(DRV2605_ADDR, 0x10, 0x00);
  wr(DRV2605_ADDR, 0x13, 0x64);   // audio-to-vibe max
  uint8_t fb; if (rd(DRV2605_ADDR, 0x1A, &fb, 1)) wr(DRV2605_ADDR, 0x1A, fb & 0x7F);   // ERM mode
  uint8_t c3; if (rd(DRV2605_ADDR, 0x1D, &c3, 1)) wr(DRV2605_ADDR, 0x1D, c3 | 0x20);   // ERM open loop
  wr(DRV2605_ADDR, 0x03, 0x01);   // effect library 1 (ERM)
  s_hapticOk = true;
}

// ---- PCF8563 ------------------------------------------------------------------
static uint8_t bcd2(uint8_t v) { return (v >> 4) * 10 + (v & 15); }
static uint8_t tobcd(uint8_t v) { return ((v / 10) << 4) | (v % 10); }

// Days since 1970-01-01 for a civil date (Howard Hinnant's algorithm).
static int32_t daysFromCivil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  int32_t era = (y >= 0 ? y : y - 399) / 400;
  unsigned yoe = (unsigned)(y - era * 400);
  unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int32_t)doe - 719468;
}

static void civilFromDays(int32_t z, int& y, unsigned& m, unsigned& d) {
  z += 719468;
  int32_t era = (z >= 0 ? z : z - 146096) / 146097;
  unsigned doe = (unsigned)(z - era * 146097);
  unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  y = (int)yoe + era * 400;
  unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
  unsigned mp = (5 * doy + 2) / 153;
  d = doy - (153 * mp + 2) / 5 + 1;
  m = mp + (mp < 10 ? 3 : -9);
  y += (m <= 2);
}

static uint32_t rtcReadLocked() {
  uint8_t r[7];
  if (!rd(PCF8563_ADDR, 0x02, r, 7)) return 0;
  if (r[0] & 0x80) return 0;                     // VL: clock integrity lost
  int y = 2000 + bcd2(r[6]);
  unsigned mo = bcd2(r[5] & 0x1F), d = bcd2(r[3] & 0x3F);
  if (y < 2024 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
  return (uint32_t)daysFromCivil(y, mo, d) * 86400UL + bcd2(r[2] & 0x3F) * 3600UL +
         bcd2(r[1] & 0x7F) * 60UL + bcd2(r[0] & 0x7F);
}

namespace TWatch {

void begin() {
  s_i2c = xSemaphoreCreateMutex();
  Wire.begin(TW_I2C_SDA, TW_I2C_SCL, 400000);
  i2cLock();
  s_pmuOk = s_pmu.init(Wire, TW_I2C_SDA, TW_I2C_SCL, AXP2101_SLAVE_ADDRESS);
  if (s_pmuOk) {
    // Rails as in LilyGO's LilyGoLib::beginPower() for the S3 watch. DC1 (ESP32) is left alone.
    s_pmu.setVbusVoltageLimit(XPOWERS_AXP2101_VBUS_VOL_LIM_4V36);
    s_pmu.setVbusCurrentLimit(XPOWERS_AXP2101_VBUS_CUR_LIM_900MA);
    s_pmu.setSysPowerDownVoltage(2600);
    s_pmu.setALDO1Voltage(3300); s_pmu.enableALDO1();   // RTC backup
    s_pmu.setALDO2Voltage(3300); s_pmu.enableALDO2();   // TFT backlight VDD
    s_pmu.setALDO3Voltage(3300); s_pmu.enableALDO3();   // touch VDD
    s_pmu.setALDO4Voltage(3300); s_pmu.enableALDO4();   // SX1262
    s_pmu.setBLDO2Voltage(3300); s_pmu.enableBLDO2();   // DRV2605 enable
    s_pmu.disableBLDO1();                                // GPS shield (not used)
    s_pmu.disableDC3();
    s_pmu.disableDC2(); s_pmu.disableDC4(); s_pmu.disableDC5();
    s_pmu.disableCPUSLDO(); s_pmu.disableDLDO1(); s_pmu.disableDLDO2();   // speaker off: we never make sound
    s_pmu.enableBattDetection();
    s_pmu.enableVbusVoltageMeasure();
    s_pmu.enableBattVoltageMeasure();
    s_pmu.enableSystemVoltageMeasure();
    s_pmu.disableIRQ(XPOWERS_AXP2101_ALL_IRQ);
    s_pmu.clearIrqStatus();
    s_pmu.enableIRQ(XPOWERS_AXP2101_PKEY_SHORT_IRQ);
    pinMode(TW_PMU_INT, INPUT_PULLUP);
    attachInterrupt(TW_PMU_INT, onPmuIrq, FALLING);
    Serial.println("[watch] AXP2101 PMU ready");
  } else {
    Serial.println("[watch] AXP2101 PMU not found: LoRa, display and touch may be unpowered");
  }
  delay(20);          // let the rails settle before the radio / display start
  hapticInit();
  uint32_t t = rtcReadLocked();
  i2cUnlock();
  if (t && !SdLogger::wallClock()) {
    SdLogger::setWallClock(t);
    Serial.printf("[watch] clock from RTC: %lu\n", (unsigned long)t);
  }
}

bool pmuOk() { return s_pmuOk; }

void loraPower(bool on) {
  if (!s_pmuOk || !i2cLock()) return;
  if (on) { s_pmu.setALDO4Voltage(3300); s_pmu.enableALDO4(); } else s_pmu.disableALDO4();
  i2cUnlock();
  if (on) delay(10);
}

void displayPower(bool on) {
  if (!s_pmuOk || !i2cLock()) return;
  if (on) s_pmu.enableALDO2(); else s_pmu.disableALDO2();
  i2cUnlock();
}

void haptic(uint8_t effect) {
  if (!s_hapticOk || !i2cLock()) return;
  wr(DRV2605_ADDR, 0x04, effect);
  wr(DRV2605_ADDR, 0x05, 0x00);
  wr(DRV2605_ADDR, 0x0C, 0x01);   // GO
  i2cUnlock();
}

bool pmuShortPress() {
  if (!s_pmuIrq || !s_pmuOk) return false;
  s_pmuIrq = false;
  if (!i2cLock()) return false;
  s_pmu.getIrqStatus();
  bool pressed = s_pmu.isPekeyShortPressIrq();
  s_pmu.clearIrqStatus();
  i2cUnlock();
  return pressed;
}

uint32_t rtcRead() {
  if (!i2cLock()) return 0;
  uint32_t t = rtcReadLocked();
  i2cUnlock();
  return t;
}

void rtcWrite(uint32_t epoch) {
  if (!epoch || !i2cLock()) return;
  int y; unsigned mo, d;
  civilFromDays((int32_t)(epoch / 86400), y, mo, d);
  uint32_t s = epoch % 86400;
  uint8_t wd = (uint8_t)((epoch / 86400 + 4) % 7);   // 1970-01-01 was a Thursday
  Wire.beginTransmission(PCF8563_ADDR);
  Wire.write(0x02);
  Wire.write(tobcd(s % 60));          // seconds (clears VL)
  Wire.write(tobcd(s / 60 % 60));
  Wire.write(tobcd(s / 3600));
  Wire.write(tobcd(d));
  Wire.write(wd);
  Wire.write(tobcd(mo));
  Wire.write(tobcd((uint8_t)(y % 100)));
  Wire.endTransmission();
  i2cUnlock();
}

void civil(uint32_t epoch, int& y, unsigned& mo, unsigned& d) { civilFromDays((int32_t)(epoch / 86400), y, mo, d); }

}  // namespace TWatch

// Battery module hook (battery.cpp, BATTERY_USE_PMU).
bool boardPmuBattery(uint16_t& mv, uint8_t& pct, bool& charging) {
  if (!s_pmuOk || !i2cLock()) return false;
  bool conn = s_pmu.isBatteryConnect();
  mv = conn ? s_pmu.getBattVoltage() : 0;
  int p = conn ? s_pmu.getBatteryPercent() : 0;
  charging = s_pmu.isCharging();
  i2cUnlock();
  pct = (uint8_t)constrain(p, 0, 100);
  return true;
}
#endif  // BOARD_TWATCH_S3
