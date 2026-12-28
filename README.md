# BLE Fingerprinter

[![Release build](https://github.com/mastashake08/ble-fingerprinter/actions/workflows/release.yml/badge.svg)](https://github.com/mastashake08/ble-fingerprinter/actions/workflows/release.yml)
[![Latest release](https://img.shields.io/github/v/release/mastashake08/ble-fingerprinter)](https://github.com/mastashake08/ble-fingerprinter/releases/latest)

A passive, receive-only Bluetooth Low Energy (BLE) situational-awareness and
anti-stalking node for the **Seeed Studio XIAO ESP32-S3** (and the S3 Sense).
Instead of listing raw MAC addresses, it identifies what each nearby device
is, watches how persistently each one stays near you, and raises a
**FOLLOWING** alert on a phone dashboard served from its own Wi-Fi network.
No app, no internet and no external display are needed.

It recognizes:

| Category | Devices |
|---|---|
| Personal trackers | Apple AirTag, third-party Find My trackers, Samsung SmartTag, Tile |
| Surveillance gear | Axon body cams and fleet devices, Flock Safety ALPR cameras, Meta / Ray-Ban smart glasses |
| Drones | Any drone broadcasting FAA / ASTM F3411 Remote ID over Bluetooth 4 |
| Everything else | Apple phones, Macs and AirPods; vendors from Bluetooth company IDs and MAC prefixes; randomized addresses |

## Contents

- [Hardware](#hardware)
- [Install](#install)
- [Using the dashboard](#using-the-dashboard)
- [How "Following" alerts work](#how-following-alerts-work)
- [SD card logging](#sd-card-logging)
- [Power, Eco mode and Wi-Fi settings](#power-eco-mode-and-wi-fi-settings)
- [Configuration](#configuration)
- [Releases](#releases)
- [Limitations](#limitations)
- [Guardrail: receive-only](#guardrail-receive-only)

## Hardware

- **Required:** a Seeed Studio XIAO ESP32-S3 (8 MB PSRAM, 8 MB flash) and a USB-C cable.
- **Optional:** the XIAO ESP32-S3 **Sense** expansion board with a FAT32 microSD card, for logging.
- **Optional:** a LiPo battery. To show its charge level, add a 1:2 resistor divider (two 200 kΩ resistors from **BAT+** to **GND**, with the midpoint on **D0 / A0, GPIO1**). Without it, the dashboard header shows "USB".

## Install

### Option A: flash a release (no toolchain)

1. Download `ble-fingerprinter-vX.Y.Z-factory.bin` from the [latest release](https://github.com/mastashake08/ble-fingerprinter/releases/latest).
2. Flash it at offset `0x0`:

   ```sh
   pip install esptool
   esptool.py --chip esp32s3 write_flash 0x0 ble-fingerprinter-vX.Y.Z-factory.bin
   ```

   If the port isn't detected, hold **BOOT** while plugging in the USB cable.

   You can also use a browser-based flasher such as [ESP Web Tools](https://esphome.github.io/esp-web-tools/) or Espressif's [ESP Launchpad](https://espressif.github.io/esp-launchpad/), with the same file at `0x0`.

### Option B: build from source

Requires [PlatformIO](https://platformio.org/install/cli).

```sh
git clone https://github.com/mastashake08/ble-fingerprinter.git
cd ble-fingerprinter
pio run                 # build
pio run -t upload       # flash over USB-C
pio device monitor      # serial log at 115200 baud
```

The dashboard (`data/index.html`) is embedded into the firmware at build
time, so there is no separate filesystem upload.

### Updating

After the first install, the dashboard can install new firmware over Wi-Fi:
open **Storage & system → Firmware update** and choose `firmware-vX.Y.Z.bin`
from a release, or `.pio/build/seeed_xiao_esp32s3/firmware.bin` from your own
build. Updates are only allowed once a Wi-Fi password is set, so that nobody
nearby can flash the device while the network is open.

## Using the dashboard

1. Power the board, then join the Wi-Fi network **`BLE-Fingerprinter`** from your phone.
2. The captive portal opens the dashboard automatically. If it doesn't, browse to **`http://192.168.4.1`**.
   To download logs or hear Geiger audio, open that address in Safari or Chrome instead of the pop-up sign-in window, which can't save files and may block sound.
3. Turn on **Moving Mode** while walking or driving, so that a device that keeps reappearing is flagged even if its signal stays steady (for example, a tag hidden in your bag).
4. Each device card offers:
   - **Tap the card** to see its details and a 30-minute signal-strength graph.
   - **Geiger** opens a live signal gauge with clicks that speed up as you get closer, for physically locating a device.
   - **Ignore** whitelists your own devices. The ignore list survives reboots.
5. Turn on **Alert sound** to get an alarm (plus vibration on Android) when a new Following alert fires, and a chirp when a new drone appears. Keep the page open with the screen on, because phones pause sound when locked.

The tabs filter the list by All, Trackers, Surveillance, Drones, Apple and
Ignored. **What the colors mean** at the bottom of the page explains the color
coding.

Drone cards show Remote ID data as it arrives: the drone's ID, aircraft type,
position, altitude, speed and heading, plus the pilot's position and operator
ID if broadcast. Positions link to Google Maps.

**Status LED:** a slow heartbeat normally, and fast blinking while any
FOLLOWING alert is active. It stays off while an SD card is mounted, because
the card shares the LED's pin (GPIO21).

## How "Following" alerts work

Phones change their random Bluetooth address about every 15 minutes, while
trackers, body cams and vehicle beacons keep theirs for much longer. The
firmware splits time into **5-minute buckets** and remembers the last six
(30 minutes). A device raises a **FOLLOWING** alert when all of these hold:

1. It was seen in **at least 3 different buckets**, over at least 15 minutes.
2. It is **not stationary**: its smoothed signal strength varied by more than
   12 dB, or you have turned on **Moving Mode**.
3. You haven't **ignored** it.

Signal strength is smoothed before the 12 dB test because raw readings bounce
around by that much even when nothing moves.

Find My trackers that are separated from their owner are tracked by their
broadcast key rather than their MAC address. The dashboard shows them with an
`FM-` ID.

## SD card logging

On the Sense board, insert a FAT32 microSD card. It is detected at boot, or
later with **Retry SD** in the dashboard. Each boot starts a new session in
`/ble-fingerprinter/`:

| File | Contents |
|---|---|
| `sNNNN_devices.csv` | Every device seen, written once a minute: ID, type, vendor, name, signal, buckets, duration, sightings, following and ignored flags |
| `sNNNN_alerts.csv` | One row each time a FOLLOWING alert fires |
| `sNNNN_drones.csv` | One row per Remote ID drone, once a minute |

Timestamps are uptime plus real time, which the dashboard copies from your
phone when it connects. **Storage & system → SD card & logs** lists the log
files, downloads them and deletes old sessions.

## Power, Eco mode and Wi-Fi settings

- **Eco mode** (dashboard toggle) extends battery life. It lowers the CPU clock, Wi-Fi transmit power and BLE scan duty, and turns the Wi-Fi network off after 3 minutes with no phone connected. Scanning and alerts keep running. The network comes back when you press **BOOT** or when a FOLLOWING alert fires.
- **Wi-Fi settings** (dashboard panel): change the network name and password.
- **Hide Wi-Fi network** (dashboard toggle): stops broadcasting the network name. Join it manually with Settings → Wi-Fi → Other… and the exact name.
- **Wi-Fi reset:** hold **BOOT** for 5 seconds to restore the default network name (`BLE-Fingerprinter`) with no password. A hidden network stays hidden, so turn that off from the dashboard or with the serial command `hidden off`.

Settings are saved on the device and survive reboots.

**Serial console** (115200 baud): `eco on|off`, `hidden on|off`, `sd`,
`ssid <name>`, `pass [<password>]`, `wifi reset`.

## Configuration

Every tunable is in [`src/config.h`](src/config.h): scan timing, bucket size,
alert thresholds, Eco mode, default network settings, battery pin and SD pins.

Flock Safety MAC prefixes and service UUIDs are empty placeholders in
[`src/fingerprinter.cpp`](src/fingerprinter.cpp). Until you add values
verified from your own captures, Flock cameras are detected by device name
only.

[`CLAUDE.md`](CLAUDE.md) holds the full design spec.

### Source layout

```text
src/
├── main.cpp           task setup, serial console, LED
├── config.h           tunables
├── ble_scanner.*      passive NimBLE scanner
├── fingerprinter.*    advertisement parser and device classifier
├── persistence.*      device registry, time buckets, Following alerts
├── remote_id.*        drone Remote ID decoder
├── web_server.*       web server, WebSocket, firmware update
├── power.*            Wi-Fi network and Eco mode
├── sd_logger.*        SD card logging
└── battery.*          battery voltage
data/index.html        dashboard (embedded in the firmware)
```

## Releases

Pushing a version tag (`v*`) runs [`.github/workflows/release.yml`](.github/workflows/release.yml).
The workflow builds the firmware and publishes a GitHub release with these files:

| File | Use |
|---|---|
| `ble-fingerprinter-vX.Y.Z-factory.bin` | Full image for a first install, flashed at `0x0` |
| `firmware-vX.Y.Z.bin` | App only, for Wi-Fi updates or flashing at `0x10000` |
| `bootloader-*.bin`, `partitions-*.bin`, `boot_app0.bin` | Individual parts, for manual flashing |
| `SHA256SUMS.txt` | Checksums |

To cut a release:

```sh
git tag -a v1.2.3 -m "v1.2.3"
git push origin v1.2.3
```

## Limitations

- Scanning is passive, so the firmware only sees advertising packets. Names sent only in scan responses are missed.
- Detection relies on known signatures. A device that hides or changes its identifiers can be missed, so a clean dashboard doesn't prove nothing is there.
- Drone Remote ID covers Bluetooth 4 only. Bluetooth 5 Long Range and Wi-Fi Remote ID, which many drones use instead, are not decoded.
- Axon's `00:50:C2` prefix is a block shared with other companies, so matches on it alone are low confidence.

## Guardrail: receive-only

The firmware never transmits on Bluetooth. Active scanning is off, and the
NimBLE peripheral, central and broadcaster roles are compiled out, so it
cannot connect to, advertise to, or interfere with any device. Its only
transmitter is the Wi-Fi network that serves the dashboard.
