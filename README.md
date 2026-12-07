# BLE Fingerprinter

Passive, receive-only BLE situational-awareness / anti-stalking node for the
Seeed Studio XIAO ESP32-S3 (and S3 Sense). It classifies nearby BLE devices
(AirTags and Find My trackers, SmartTags, Tile, Meta smart glasses, Axon and
Flock signatures), tracks how persistently each one appears across rolling
5-minute buckets, and raises **FOLLOWING** alerts on a phone dashboard served
from its own Wi-Fi access point.

The full design spec is in [CLAUDE.md](CLAUDE.md).

## Build & flash

```sh
pio run                 # build
pio run -t upload       # flash over USB-C
pio device monitor      # serial log (115200)
```

The dashboard (`data/index.html`) is embedded into the firmware at build
time, so there is no separate filesystem upload.

## Use

1. Power the board, then join Wi-Fi **`BLE-Fingerprinter`** from your phone.
2. The captive portal opens the dashboard. If it doesn't, browse to
   `http://192.168.4.1`. For Geiger audio, open it in Safari or Chrome rather
   than the captive-portal sheet, because the sheet may block Web Audio.
3. Turn on **Moving Mode** while walking or driving, so that anything that
   keeps reappearing is flagged even if its RSSI stays steady (for example, a
   tag in your bag).
4. On any row, **Geiger** opens a live RSSI gauge and starts Geiger clicks
   for foxhunting (clicks speed up as you get closer), and **Ignore** whitelists your own devices (saved to NVS).

The status LED does a slow heartbeat normally and blinks fast while any
FOLLOWING alert is active.

## Battery level

The XIAO ESP32-S3 has no on-board battery monitor. To show battery level on the
dashboard, wire a 1:2 divider (two 200 kΩ resistors) from **BAT+** to **GND**
with the midpoint on **D0 / A0 (GPIO1)**. Without it, the header shows "USB".
The pin and ratio are `BATTERY_ADC_PIN` / `BATTERY_DIVIDER_RATIO` in
`src/config.h`.

## Tuning

All thresholds (scan timing, bucket size, alert rules, AP credentials) are in
`src/config.h`. Flock OUIs and service UUIDs are empty placeholders in
`src/fingerprinter.cpp`; fill them in from verified captures.

## SD card logging

On the XIAO ESP32-S3 Sense, insert a FAT32 microSD card before powering on.
If a card is detected at boot, each boot starts a new session in
`/ble-fingerprinter/`:

- `sNNNN_devices.csv`: every device seen, written once a minute (ID, type,
  vendor, name, RSSI, buckets, duration, sightings, following/ignored flags)
- `sNNNN_alerts.csv`: one row each time a FOLLOWING alert is raised

Timestamps are uptime plus Unix time, which the dashboard sets from your phone
when it connects. While a card is in, the status LED is off (it shares GPIO21
with the card). Without a card the LED works as usual.

## Guardrail

Strictly passive. Active scanning is off and the NimBLE peripheral, central,
and broadcaster roles are compiled out, so the firmware never transmits on BLE.
