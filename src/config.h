#pragma once
// ---------------------------------------------------------------------------
// config.h — every tunable for the BLE fingerprinter lives here. Board pins
// and features are in board.h.
// ---------------------------------------------------------------------------
#include <stdint.h>
#include "board.h"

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

// ----- Battery sense (pins in board.h) -----------------------------------------
#define BATTERY_SAMPLE_MS      5000UL
#define BATTERY_MIN_PRESENT_MV 2800        // below this: no divider/battery detected

// ----- Optional MicroSD CSV logging (pins in board.h) --------------------------
// Compiled in with -DENABLE_SD_LOGGING. The card is detected at boot. On the
// XIAO Sense, CS shares GPIO21 with the user LED (LED off while a card is in).
#define SD_LOG_DIR            "/ble-fingerprinter"
#define SD_SNAPSHOT_MS        60000UL       // device snapshot cadence
#define SD_MAX_LIST_FILES     200           // log files listed in the dashboard

// ----- Task layout ------------------------------------------------------------
#define CORE_BLE              0             // NimBLE host + aggregator
#define CORE_NET              1             // WebSocket broadcaster, AsyncTCP, DNS
#define AGGREGATOR_STACK      6144
#define BROADCAST_STACK       8192

// ----- LoRa + Reticulum / LXMF (boards with HAS_LORA) ---------------------------
// Radio defaults; all of these are changeable from the dashboard (saved to NVS).
// Every node you talk to must use the same frequency, bandwidth, SF and CR.
// You are responsible for using a frequency and power that are legal where you are.
#define LORA_DEFAULT_FREQ_MHZ   915.0f
#define LORA_DEFAULT_BW_KHZ     125.0f
#define LORA_DEFAULT_SF         8
#define LORA_DEFAULT_CR         5          // 4/5
#define LORA_DEFAULT_TX_DBM     17         // output power at the antenna connector
#ifndef LORA_MAX_TX_DBM
#define LORA_MAX_TX_DBM         28         // Heltec V4 FEM maximum (board.h may lower it)
#endif
#define RNS_DISPLAY_NAME_PREFIX "BLE Fingerprinter"
#define RNS_ANNOUNCE_FIRST_MS   15000UL    // first announce after boot
#define RNS_DEFAULT_ANNOUNCE_MIN 30        // re-announce interval (0 = only on demand)
#define RNS_MAX_OPERATORS       8          // LXMF addresses allowed to send commands
#define RNS_MAX_PEERS           16         // recently heard LXMF peers shown in the dashboard
#define RNS_TX_GAP_MS           4000UL     // minimum gap between outgoing LXMF messages
#define RNS_OUTBOX_LEN          8
#define RNS_MSG_MAX_CONTENT     240        // bytes of text per LXMF message (longer replies are split)
#define RNS_NOTIFY_DRONE_MS     (30UL * 60UL * 1000UL)  // re-notify the same drone at most every 30 min
#define RNS_TASK_STACK          16384
