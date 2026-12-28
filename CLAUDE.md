# CLAUDE.md — XIAO ESP32-S3 BLE OUI & Payload Fingerprinter

## 1. Project Overview
This firmware turns a **Seeed Studio XIAO ESP32-S3** (including the XIAO ESP32-S3 Sense) into a passive, receive-only Bluetooth Low Energy (BLE) situational awareness and anti-stalking fingerprinter. Rather than dumping raw MAC addresses, the firmware classifies devices in real time using MAC OUI prefixes, Bluetooth SIG Company IDs, and Manufacturer-Specific Data payloads, and tracks device persistence across rolling time buckets to flag trackers or surveillance devices following the user.

### Core Legal & Operational Guardrail
- **Strictly Passive (RX-Only):** Do NOT implement active BLE GATT connection flooding, spoofing, jamming, or deauthentication attacks. All scanning must use passive `BLE_SCAN_TYPE_PASSIVE` intervals.

---

## 2. Target Hardware & Build Environment
- **Board:** Seeed Studio XIAO ESP32-S3 (`seeed_xiao_esp32s3`)
- **MCU:** ESP32-S3R8 (Dual-core Xtensa LX7 @ 240 MHz, 8 MB Octal PSRAM, 8 MB Flash)
- **Framework:** PlatformIO (`framework = arduino`, `platform = espressif32`) or Arduino IDE with `BOARD_HAS_PSRAM` enabled.
- **Radio Coexistence:** Uses both BLE passive scanning (Core 0) and a lightweight SoftAP + Async WebSocket server (Core 1) for live mobile visualization without external displays.
- **Onboard Pinout Reference:**
  - User LED (Active LOW): `GPIO21`
  - Sense Board MicroSD SPI (if logging CSV): `CS = GPIO21` (note conflict with User LED on Sense variant; guard SD logging behind `#ifdef ENABLE_SD_LOGGING` — enabled by default; the card is auto-detected at boot and the LED is used only when no card is present), `SCK = GPIO7`, `MISO = GPIO8`, `MOSI = GPIO9`.

---

## 3. Repository Architecture
Keep the codebase modular so future RF modules (Wi-Fi probe monitor, Drone Remote ID, RSSI Foxhunter) can plug into the same SoftAP WebSocket UI:

```text
├── platformio.ini
├── CLAUDE.md
├── data/
│   └── index.html              # Single-file dark-mode mobile WebSocket dashboard (gzipped or LittleFS)
└── src/
    ├── main.cpp                # Dual-core task orchestration, SoftAP setup, WebSocket broadcaster
    ├── config.h                # Scan intervals, bucket durations, RSSI thresholds, AP credentials
    ├── ble_scanner.h/.cpp      # Passive NimBLE scanner callback & raw AD structure parser
    ├── fingerprinter.h/.cpp    # OUI table, Company ID matcher, & payload signature classifier
    ├── persistence.h/.cpp      # Rolling 5-minute time-bucket tracker & "Following You" alert engine
    └── web_server.h/.cpp       # ESPAsyncWebServer + WebSocket JSON state emitter
```

---

## 4. Technical Requirements & Implementation Rules

### A. BLE Stack Selection (`NimBLE-Arduino`)

* Always use **`NimBLE-Arduino`** (`h2zero/NimBLE-Arduino`) instead of the bloated Bluedroid stack to preserve RAM/Flash and prevent Wi-Fi/BLE coexistence crashes.
* Configure passive scanning (`setActiveScan(false)`) with `interval = 100ms` and `window = 80ms` so the radio leaves enough time slices for the SoftAP WebSocket UI.
* Allocate the device tracking registry and OUI lookup tables in **PSRAM** (`ps_malloc` or `std::vector` with PSRAM allocator) to support 500+ unique tracked devices without exhausting internal SRAM.

### B. Vendor & Device Classification (`fingerprinter.cpp`)

Parse raw advertising data (`AD Structures`: `[Length][Type][Data...]`) and MAC address prefixes (`XX:XX:XX`) in order of specificity:

1. **Manufacturer Specific Data (`AD Type 0xFF`) — First 2 Bytes (Little Endian Company ID):**
   * `0x004C` (**Apple Inc.**):
     * Subtype `0x12` (Find My network) / payload length `27` bytes with status byte flags -> Classify as **`APPLE_AIRTAG`** (distinguish registered vs. separated/unowned FindMy accessory state via bitmask).
     * Subtype `0x07` -> `APPLE_AIRPODS`
     * Subtype `0x10` -> `APPLE_NEARBY_INFO` (iPhone/iPad/Mac)
   * `0x0075` (**Samsung Electronics**):
     * Service UUID `0xFD5A` (`AD Type 0x16` / `0x03`) -> Classify as **`SAMSUNG_SMARTTAG`**
   * `0x01AB` or `0x058E` (**Meta Platforms / Luxottica**):
     * Classify as **`META_SMART_GLASSES`** (Ray-Ban Meta / Oakley Meta)
   * `0x0642` / Tile Service UUID `0xFEED` -> Classify as **`TILE_TRACKER`**

2. **OUI Prefix & Local Name (`AD Type 0x08` / `0x09`) Surveillance Signatures:**
   * **Axon Enterprise (Body Cams / Fleet / Taser Signal):** Match Axon OUI prefixes (`00:25:DF`, `00:50:C2` ranges, or local name prefixes `Axon`, `AB3`, `AB4`, `Fleet`) -> Classify as **`AXON_DEVICE`**.
   * **Flock Safety (ALPR Cameras):** Match Flock Safety OUI prefixes / BLE provisioning beacons (local names matching `Flock-` or known Espressif/Telit OUIs paired with Flock service UUIDs) -> Classify as **`FLOCK_ALPR`**.
   * **Unknown / Randomized MAC:** If `(mac[0] & 0x02) != 0` (Locally Administered Address bit set) and no known Company ID matches -> Classify as **`RANDOMIZED_BLE`**.

### C. "Following You" Persistence Engine (`persistence.cpp`)

Modern smartphones rotate randomized MAC addresses roughly every 15 minutes, whereas AirTags, SmartTags, Tile trackers, body cameras, and fixed/vehicle-mounted beacons maintain static MACs or rotating FindMy keys across longer windows.

Implement a **Rolling Time-Bucket Filter**:

* Divide uptime into **5-minute buckets** (`BUCKET_DURATION_MS = 300000`). Maintain a sliding window of the last **6 buckets (30 minutes)**.
* For each detected device key (static MAC address, or payload fingerprint hash for FindMy beacons):
  * Record `first_seen_ms`, `last_seen_ms`, `min_rssi`, `max_rssi`, `sighting_count`, and a bitmask `bucket_flags` (`uint8_t`) tracking which 5-minute buckets the device appeared in.
* **Persistence Alert Trigger (`is_following = true`):**
  * Flag a device as **`FOLLOWING_ALERT`** if:
    1. It appears in **3 or more distinct 5-minute buckets** (spanning at least 15+ minutes), **AND**
    2. It is NOT a stationary router/beacon (i.e., either RSSI variance exceeds `12 dB` indicating movement alongside the user, OR the user marks "Moving Mode" in the UI), **AND**
    3. The device is not explicitly muted/whitelisted by the user in the UI (`user_ignored == false`).

### D. Mobile WebSocket Dashboard (`data/index.html` & `web_server.cpp`)

* Spin up SoftAP `BLE-Fingerprinter` (`192.168.4.1`) with Captive Portal DNS redirection so an iPhone connects and opens the dashboard automatically.
* Push compact JSON state frames over WebSocket (`/ws`) every **1,000 ms** (never push on every single BLE packet callback, which will starve the TCP/IP stack):

  ```json
  {
    "uptime_s": 942,
    "active_bucket": 3,
    "counts": { "airtag": 1, "smarttag": 0, "meta_glasses": 1, "axon": 0, "flock": 1, "total": 24 },
    "alerts": [
      { "id": "AA:BB:CC:11:22:33", "type": "APPLE_AIRTAG", "vendor": "Apple", "rssi": -61, "buckets": 4, "duration_m": 18 }
    ],
    "devices": []
  }
  ```

* Provide one-tap **Ignore/Whitelist** and **Geiger RSSI Lock** buttons per device row in the UI so the user can isolate a single flagged MAC and track its real-time signal strength audio-visually.

---

## 5. Coding & Performance Conventions

* **Zero Blocking Delays:** Never call `delay()` inside BLE scan callbacks or WebSocket handlers. Use `millis()` state machines and FreeRTOS queues (`xQueueSendFromISR` / `xQueueSend`) to pass parsed `DetectionEvent` structs from the NimBLE scan task to the state aggregator.
* **Thread Safety:** Guard the shared `DeviceRegistry` map with a FreeRTOS mutex (`SemaphoreHandle_t`) when updating from the BLE task and serializing JSON in the WebSocket broadcast task.
* **Memory Hygiene:** Pre-allocate `ArduinoJson` `JsonDocument` buffers (or reuse a static `DynamicJsonDocument` in PSRAM) to prevent heap fragmentation during long field captures.

---

## 6. Additional Boards (added after the original spec)

The same firmware builds for three boards; pins and feature flags live in `src/board.h`, one PlatformIO env each. Every board keeps **all** XIAO features.

| Env | Board | Extra features |
|---|---|---|
| `seeed_xiao_esp32s3` (default) | XIAO ESP32-S3 / Sense | — |
| `heltec_wifi_lora_32_v4` | Heltec WiFi LoRa 32 V4.2/V4.3 (not V4-R8) | `HAS_LORA`: SX1262 + FEM, Reticulum/LXMF node; optional external SD module |
| `lilygo_twatch_s3` | LilyGo T-Watch S3, 915 MHz | `HAS_LORA` + `HAS_TOUCH_UI`: LovyanGFX touchscreen UI, DRV2605 haptics, AXP2101 battery, PCF8563 clock |

Rules for the LoRa / Reticulum layer (`lora_radio.*`, `rns_node.*`, `lxmf.*`):

* **BLE stays strictly passive.** LoRa transmits only Reticulum announces, replies to authorized operators, and the notifications they enabled; CAD (listen-before-talk) before every frame; TX power limited to `LORA_MAX_TX_DBM`.
* Commands are accepted only from authorized LXMF addresses (dashboard-managed, NVS-persisted) **and** only with a valid Ed25519 signature from that operator's key.
* Over-the-air framing must stay RNode-compatible (1-byte header, split flag for >254-byte packets).
* The Reticulum node runs in its own task; it never holds its own mutex while taking the registry lock.
* Each alert consumer (SD, LoRa, screen) reads new alerts through `Persistence::popNewAlert(…, consumer)`.
