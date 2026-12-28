#pragma once
// ---------------------------------------------------------------------------
// config.h — every tunable for the XIAO ESP32-S3 BLE fingerprinter lives here.
// ---------------------------------------------------------------------------
#include <stdint.h>

// ----- SoftAP / dashboard ---------------------------------------------------
#define AP_SSID               "BLE-Fingerprinter"   // default; changeable in the dashboard (NVS)
#define AP_PASSWORD           ""            // default; "" = open network (easiest captive-portal flow).
                                            // >= 8 chars = WPA2. Changeable in the dashboard (NVS).
#define WIFI_RESET_HOLD_MS    5000UL        // hold BOOT this long to restore the defaults above
#define AP_CHANNEL            6
#define AP_MAX_CLIENTS        2
#define AP_IP_OCTETS          192, 168, 4, 1
#define DNS_PORT              53
#define AP_HIDDEN_DEFAULT     false         // initial "Hide Wi-Fi" setting (dashboard toggle, saved to NVS)

// ----- Eco mode (dashboard toggle, saved to NVS) ------------------------------
#define ECO_AP_IDLE_MS        (3UL * 60UL * 1000UL)  // AP off after 3 min with no client
#define ECO_SCAN_INTERVAL_MS  300           // 10% BLE duty; trackers beacon every ~1-2 s
#define ECO_SCAN_WINDOW_MS    30
#define ECO_CPU_MHZ           80            // lowest clock that supports Wi-Fi + BLE
#define ECO_WIFI_TX_POWER     WIFI_POWER_8_5dBm
#define BOOT_BUTTON_PIN       0             // XIAO BOOT button (active LOW): wakes the AP

// ----- BLE passive scan ------------------------------------------------------
// interval/window are in milliseconds. The 20 ms gap per interval is radio
// time handed back to Wi-Fi coexistence for the SoftAP.
#define SCAN_INTERVAL_MS      100
#define SCAN_WINDOW_MS        80

// ----- Event pipeline ---------------------------------------------------------
#define DETECTION_QUEUE_LEN   128           // DetectionEvents buffered between NimBLE task and aggregator

// ----- Registry / persistence -------------------------------------------------
#define MAX_TRACKED_DEVICES   768           // registry slots, allocated in PSRAM
#define MAX_IGNORED_DEVICES   64            // persisted to NVS
#define BUCKET_DURATION_MS    300000UL      // 5-minute buckets
#define BUCKET_WINDOW         6             // sliding window = 6 buckets (30 min)
#define FOLLOW_MIN_BUCKETS    3             // distinct buckets required to raise FOLLOWING_ALERT
#define FOLLOW_MIN_SPAN_MS    (15UL * 60UL * 1000UL)
#define FOLLOW_RSSI_SPREAD_DB 12            // (max_rssi - min_rssi) > this => moving with user
#define DEVICE_EXPIRE_MS      (BUCKET_DURATION_MS * BUCKET_WINDOW)  // drop after 30 min unseen
#define ACTIVE_DEVICE_MS      60000UL       // "currently visible" = seen in the last 60 s
#define HIST_MINUTES          30            // per-device RSSI history: strongest smoothed RSSI per minute
#define MAX_DRONES            16            // Remote ID drones tracked at once (PSRAM)

// ----- WebSocket broadcaster ------------------------------------------------
#define WS_FRAME_PERIOD_MS    1000          // full state frame cadence
#define WS_LOCK_PERIOD_MS     250           // Geiger-lock mini-frame cadence (only while locked)
#define WS_MAX_DEVICES_FRAME  60            // rows in "devices" (alerts/trackers sorted first)
#define JSON_OUT_BUF_SIZE     (40 * 1024)   // PSRAM serialization buffer (frames that don't fit are skipped)

// ----- Status LED (XIAO user LED, active LOW) -------------------------------
#define LED_PIN               21

// ----- Battery sense -----------------------------------------------------------
// The XIAO ESP32-S3 has no on-board battery monitor: wire a 1:2 divider
// (2 x 200k, BAT+ -> pin -> GND) to this ADC pin. GPIO1 = D0/A0.
// Set to -1 to disable.
#define BATTERY_ADC_PIN        1
#define BATTERY_DIVIDER_RATIO  2.0f
#define BATTERY_SAMPLE_MS      5000UL
#define BATTERY_MIN_PRESENT_MV 2800        // below this: no divider/battery detected

// ----- Optional MicroSD CSV logging (XIAO ESP32-S3 Sense expansion board) ----
// Compiled in with -DENABLE_SD_LOGGING (default). The card is detected at boot;
// CS shares GPIO21 with the user LED, so the LED is off only when a card is in.
#define SD_CS_PIN             21
#define SD_SCK_PIN            7
#define SD_MISO_PIN           8
#define SD_MOSI_PIN           9
#define SD_LOG_DIR            "/ble-fingerprinter"
#define SD_SNAPSHOT_MS        60000UL       // device snapshot cadence
#define SD_MAX_LIST_FILES     200           // log files listed in the dashboard

// ----- Task layout ------------------------------------------------------------
#define CORE_BLE              0             // NimBLE host + aggregator
#define CORE_NET              1             // WebSocket broadcaster, AsyncTCP, DNS
#define AGGREGATOR_STACK      6144
#define BROADCAST_STACK       8192
