#pragma once
// ---------------------------------------------------------------------------
// board.h — per-board pins and features. Exactly one BOARD_* is defined by the
// PlatformIO environment (see platformio.ini):
//
//   BOARD_XIAO_S3     Seeed Studio XIAO ESP32-S3 / S3 Sense      (env seeed_xiao_esp32s3)
//   BOARD_HELTEC_V4   Heltec WiFi LoRa 32 V4 (V4.2 / V4.3)       (env heltec_wifi_lora_32_v4)
//   BOARD_TWATCH_S3   LilyGo T-Watch S3 (SX1262 LoRa, 915 MHz)   (env lilygo_twatch_s3)
//
// Feature flags:
//   HAS_LORA          SX1262 radio + Reticulum / LXMF node (rns_node.cpp)
//   HAS_TOUCH_UI      on-device touchscreen UI (watch_ui.cpp)
//   HAS_OLED          on-board OLED status screen (oled_status.cpp)
// ---------------------------------------------------------------------------

#if !defined(BOARD_XIAO_S3) && !defined(BOARD_HELTEC_V4) && !defined(BOARD_TWATCH_S3)
  #define BOARD_XIAO_S3   // Arduino IDE builds without a PlatformIO env
#endif

// ===========================================================================
#if defined(BOARD_XIAO_S3)
// ===========================================================================
#define BOARD_NAME            "xiao_esp32s3"
#define BOARD_LABEL           "XIAO ESP32-S3"

#define BOOT_BUTTON_PIN       0             // BOOT (active LOW): wakes the AP, hold 5 s = Wi-Fi reset

#define LED_PIN               21            // user LED
#define LED_ACTIVE_LOW        1
#define SD_SHARES_LED_PIN     1             // Sense board: SD CS is GPIO21 too

// Battery: no on-board monitor. Wire a 1:2 divider (2 x 200k, BAT+ -> pin -> GND).
#define BATTERY_ADC_PIN       1             // D0 / A0. -1 = disabled
#define BATTERY_DIVIDER_RATIO 2.0f
#define BATTERY_ADC_CTRL_PIN  -1
#define BATTERY_ADC_ATTEN     ADC_11db

// MicroSD on the Sense expansion board (shares the default SPI bus: no radio here).
#define SD_CS_PIN             21
#define SD_SCK_PIN            7
#define SD_MISO_PIN           8
#define SD_MOSI_PIN           9
#define SD_OWN_SPI_BUS        0
#define SD_WIRING_HINT        "Sense expansion board seated"

// ===========================================================================
#elif defined(BOARD_HELTEC_V4)
// ===========================================================================
// Pins from Heltec's V4 pin map and Meshtastic's heltec_v4 variant. This is the
// ESP32-S3R2 board (2 MB PSRAM). The V4-R8 (ESP32-S3R8) moves several pins and
// is NOT supported by this environment.
#define BOARD_NAME            "heltec_v4"
#define BOARD_LABEL           "Heltec WiFi LoRa 32 V4"
#define HAS_LORA              1

#define BOOT_BUTTON_PIN       0             // PRG button (active LOW)

#define LED_PIN               35            // white user LED
#define LED_ACTIVE_LOW        0
#define SD_SHARES_LED_PIN     0

// Battery: on-board divider on GPIO1, enabled by driving ADC_CTRL (GPIO37) HIGH.
#define BATTERY_ADC_PIN       1
#define BATTERY_DIVIDER_RATIO (4.9f * 1.045f)
#define BATTERY_ADC_CTRL_PIN  37
#define BATTERY_ADC_CTRL_ON   HIGH
#define BATTERY_ADC_ATTEN     ADC_2_5db     // high-impedance divider: low attenuation reads more accurately

// No SD slot on the board. An external SPI microSD module can be wired to these
// header pins; it gets its own SPI bus so it never collides with the radio.
#define SD_CS_PIN             4
#define SD_SCK_PIN            47
#define SD_MISO_PIN           48
#define SD_MOSI_PIN           6
#define SD_OWN_SPI_BUS        1
#define SD_WIRING_HINT        "external SD module wired CS=4 SCK=47 MISO=48 MOSI=6, 3V3 and GND"

// SX1262
#define LORA_SCK              9
#define LORA_MISO             11
#define LORA_MOSI             10
#define LORA_CS               8
#define LORA_RST              12
#define LORA_BUSY             13
#define LORA_DIO1             14
#define LORA_TCXO_V           1.8f
#define LORA_DIO2_RF_SWITCH   1
#define LORA_MAX_CHIP_DBM     22            // SX1262 limit; the FEM adds gain on top

// RF front end. V4.2 has a GC1109, V4.3 a KCT8103L; detected at boot from GPIO2.
#define LORA_FEM_POWER        7             // VFEM LDO enable (HIGH = on)
#define LORA_FEM_CSD          2             // chip enable on both FEMs (HIGH = on)
#define LORA_GC1109_CPS       46            // GC1109: HIGH = PA on during TX
#define LORA_KCT8103L_CTX     5             // KCT8103L: LOW = RX through LNA, HIGH = TX / bypass
#define VEXT_CTRL_PIN         36            // active LOW: powers the OLED and the antenna boost rail

// 0.96" SSD1306 128x64 OLED (status screen, oled_status.cpp), powered from Vext
#define HAS_OLED              1
#define OLED_SDA              17
#define OLED_SCL              18
#define OLED_RST              21

// ===========================================================================
#elif defined(BOARD_TWATCH_S3)
// ===========================================================================
#include "board_twatch_s3.h"
#endif

#ifndef HAS_LORA
#define HAS_LORA 0
#endif
#ifndef HAS_TOUCH_UI
#define HAS_TOUCH_UI 0
#endif
#ifndef HAS_OLED
#define HAS_OLED 0
#endif
#ifndef BOARD_HAS_LED
#define BOARD_HAS_LED (LED_PIN >= 0)
#endif
