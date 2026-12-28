#pragma once
// ---------------------------------------------------------------------------
// board_twatch_s3.h — LilyGo T-Watch S3 (ESP32-S3R8, 16 MB flash, 8 MB OPI PSRAM,
// SX1262 LoRa, ST7789 240x240 + FT6336 touch, AXP2101 PMU, DRV2605 haptic).
// Pins from LilyGO's TTGO_TWatch_Library (t-watch-s3 branch, utilities.h) and
// Meshtastic's t-watch-s3 variant. Included by board.h.
//
// No user GPIO button (the crown is the PMU power key), no LED, no SD slot.
// ---------------------------------------------------------------------------
#define BOARD_NAME            "twatch_s3"
#define BOARD_LABEL           "LilyGo T-Watch S3"
#define HAS_LORA              1
#define HAS_TOUCH_UI          1

#define BOOT_BUTTON_PIN       -1            // crown = AXP2101 power key, handled by watch_ui
#define LED_PIN               -1
#define LED_ACTIVE_LOW        0
#define SD_SHARES_LED_PIN     0

// Battery: AXP2101 fuel gauge (board_twatch_s3.cpp: boardPmuBattery()).
#define BATTERY_USE_PMU       1
#define BATTERY_ADC_PIN       -1
#define BATTERY_DIVIDER_RATIO 1.0f
#define BATTERY_ADC_CTRL_PIN  -1
#define BATTERY_ADC_ATTEN     ADC_11db

// No SD slot (SD logging is not compiled in for this board).
#define SD_CS_PIN             -1
#define SD_SCK_PIN            -1
#define SD_MISO_PIN           -1
#define SD_MOSI_PIN           -1
#define SD_OWN_SPI_BUS        0
#define SD_WIRING_HINT        "this board has no SD slot"

// Shared sensor I2C: AXP2101 (0x34), BMA423 (0x19), PCF8563 (0x51), DRV2605 (0x5A)
#define TW_I2C_SDA            10
#define TW_I2C_SCL            11
#define TW_PMU_INT            21
#define TW_RTC_INT            17
#define TW_BMA_INT            14

// Display (ST7789, SPI3) and touch (FT6336 at 0x38 on its own I2C bus)
#define TW_TFT_MOSI           13
#define TW_TFT_SCLK           18
#define TW_TFT_CS             12
#define TW_TFT_DC             38
#define TW_TFT_BL             45
#define TW_TOUCH_SDA          39
#define TW_TOUCH_SCL          40
#define TW_TOUCH_INT          16
#define TW_TOUCH_ADDR         0x38

// SX1262 (powered from AXP2101 ALDO4)
#define LORA_SCK              3
#define LORA_MISO             4
#define LORA_MOSI             1
#define LORA_CS               5
#define LORA_RST              8
#define LORA_BUSY             7
#define LORA_DIO1             9
#define LORA_TCXO_V           1.8f
#define LORA_DIO2_RF_SWITCH   1
#define LORA_MAX_CHIP_DBM     22
#define LORA_MAX_TX_DBM       22            // no external PA

#ifdef __cplusplus
#include <stdint.h>
namespace TWatch {
  void begin();                     // I2C + PMU rails; call first thing in setup()
  void loraPower(bool on);          // ALDO4
  void displayPower(bool on);       // ALDO2 (backlight VDD) + ALDO3 (touch)
  void haptic(uint8_t effect);      // DRV2605 library effect (1 = strong click, 14 = buzz, 47 = alert 750 ms)
  bool pmuShortPress();             // crown pressed since the last call
  bool pmuOk();
  uint32_t rtcRead();               // PCF8563, UTC epoch seconds; 0 if never set / battery lost
  void rtcWrite(uint32_t epoch);
  void civil(uint32_t epoch, int& y, unsigned& mo, unsigned& d);
}
#endif
