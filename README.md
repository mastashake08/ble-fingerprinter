# BLE Fingerprinter

[![Release build](https://github.com/mastashake08/ble-fingerprinter/actions/workflows/release.yml/badge.svg)](https://github.com/mastashake08/ble-fingerprinter/actions/workflows/release.yml)
[![Latest release](https://img.shields.io/github/v/release/mastashake08/ble-fingerprinter)](https://github.com/mastashake08/ble-fingerprinter/releases/latest)

A passive, receive-only Bluetooth Low Energy (BLE) situational-awareness and
anti-stalking node. Instead of listing raw MAC addresses, it identifies what
each nearby device is, watches how persistently each one stays near you, and
raises a **FOLLOWING** alert on a phone dashboard served from its own Wi-Fi
network. No app, no internet and no external display are needed.

It runs on three boards. All of them have every feature of the XIAO build; the
LoRa boards add more:

| Board | Adds |
|---|---|
| Seeed Studio XIAO ESP32-S3 / S3 Sense | (the original build) |
| Heltec WiFi LoRa 32 V4 | LoRa: control it and receive its alerts over [Reticulum](https://reticulum.network/) / LXMF, e.g. from Sideband |
| LilyGo T-Watch S3 (915 MHz) | LoRa + Reticulum, plus an on-wrist touchscreen UI with vibration alerts |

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
- [LoRa and Reticulum (Heltec V4, T-Watch S3)](#lora-and-reticulum-heltec-v4-t-watch-s3)
- [T-Watch S3 touchscreen](#t-watch-s3-touchscreen)
- [Configuration](#configuration)
- [Releases](#releases)
- [Limitations](#limitations)
- [Guardrail: receive-only](#guardrail-receive-only)

## Hardware

**XIAO ESP32-S3** (PlatformIO env `seeed_xiao_esp32s3`, release files `*-xiao_esp32s3-*`)

- A Seeed Studio XIAO ESP32-S3 (8 MB PSRAM, 8 MB flash) and a USB-C cable. Attach the U.FL Wi-Fi antenna, or the dashboard network will barely reach a metre.
- **Optional:** the XIAO ESP32-S3 **Sense** expansion board with a FAT32 microSD card, for logging.
- **Optional:** a LiPo battery. To show its charge level, add a 1:2 resistor divider (two 200 kΩ resistors from **BAT+** to **GND**, with the midpoint on **D0 / A0, GPIO1**). Without it, the dashboard header shows "USB".

**Heltec WiFi LoRa 32 V4** (env `heltec_wifi_lora_32_v4`, files `*-heltec_v4-*`)

- V4.2 or V4.3 (ESP32-S3R2). The front end (GC1109 or KCT8103L) is detected at boot. The **V4-R8** variant moves several pins and is not supported.
- **Always connect the LoRa antenna before powering it.** Transmitting without one can damage the radio.
- Battery sense is built in.
- **OLED status screen.** A short press of **PRG** cycles through four pages:
  1. **Status:** the alert banner, counts per device class, and LoRa activity.
  2. **Alerts:** Following devices first, then trackers and surveillance gear, strongest first.
  3. **LoRa:** radio settings, LXMF address, RX/TX counts and operators.
  4. **Wi-Fi:** network name, security and AP state.

  A new Following alert flashes the screen and jumps to page 1. After 30 s without a button press the screen dims to save battery (in Eco mode it turns off instead). A PRG press on a dim or dark screen only wakes it; a new alert wakes it too. The clock shows UTC.
- **Optional SD logging:** the board has no slot. Wire an SPI microSD module to CS = GPIO4, SCK = 47, MISO = 48, MOSI = 6, plus 3V3 and GND.
- The white LED is the status LED (turn it off with **Stealth mode**); the PRG button acts as BOOT.

**LilyGo T-Watch S3, 915 MHz** (env `lilygo_twatch_s3`, files `*-twatch_s3-*`)

- Battery, charging and clock come from the built-in power chip and RTC. There is no SD slot and no LED; the touchscreen and vibration motor replace them.

## Install

### Option A: flash a release (no toolchain)

1. Download your board's `ble-fingerprinter-vX.Y.Z-<board>-factory.bin` from the [latest release](https://github.com/mastashake08/ble-fingerprinter/releases/latest), where `<board>` is `xiao_esp32s3`, `heltec_v4` or `twatch_s3`.
2. Flash it at offset `0x0`:

   ```sh
   pip install esptool
   esptool.py --chip esp32s3 write_flash 0x0 ble-fingerprinter-vX.Y.Z-<board>-factory.bin
   ```

   If the port isn't detected, hold **BOOT** while plugging in the USB cable.

   You can also use a browser-based flasher such as [ESP Web Tools](https://esphome.github.io/esp-web-tools/) or Espressif's [ESP Launchpad](https://espressif.github.io/esp-launchpad/), with the same file at `0x0`.

### Option B: build from source

Requires [PlatformIO](https://platformio.org/install/cli).

```sh
git clone https://github.com/mastashake08/ble-fingerprinter.git
cd ble-fingerprinter
pio run                 # build the XIAO (default) firmware
pio run -t upload       # flash over USB-C
pio device monitor      # serial log at 115200 baud

pio run -e heltec_wifi_lora_32_v4 -t upload   # Heltec V4
pio run -e lilygo_twatch_s3 -t upload         # T-Watch S3
```

The dashboard (`data/index.html`) is embedded into the firmware at build
time, so there is no separate filesystem upload.

### Updating

After the first install, the dashboard can install new firmware over Wi-Fi:
open **Storage & system → Firmware update** and choose your board's
`ble-fingerprinter-vX.Y.Z-<board>-firmware.bin` from a release, or
`.pio/build/<env>/firmware.bin` from your own build. The dashboard refuses a
release file named for a different board. Updates are only allowed once a Wi-Fi password is set, so that nobody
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
FOLLOWING alert is active. On the XIAO it stays off while an SD card is
mounted, because the card shares the LED's pin (GPIO21).

**Stealth mode** (dashboard toggle, boards with an LED: Heltec and XIAO)
keeps the status LED dark. Scanning and alerts are unaffected. Also
available as the serial and LoRa command `stealth on|off`.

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

On the XIAO Sense board (or an SD module wired to a Heltec V4), insert a FAT32
microSD card. The T-Watch has no SD slot. It is detected at boot, or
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

- **Eco mode** (dashboard toggle) extends battery life. It lowers the CPU clock, Wi-Fi transmit power and BLE scan duty, and turns the Wi-Fi network off after 3 minutes with no phone connected. Scanning and alerts keep running. The network comes back when you press **BOOT** (on the watch: **Settings → Wi-Fi → Wake**) or when a FOLLOWING alert fires.
- **Wi-Fi settings** (dashboard panel): change the network name and password.
- **Hide Wi-Fi network** (dashboard toggle): stops broadcasting the network name. Join it manually with Settings → Wi-Fi → Other… and the exact name.
- **Wi-Fi reset:** hold **BOOT** for 5 seconds (on the watch: **Settings → Reset Wi-Fi**, tapped twice) to restore the default network name (`BLE-Fingerprinter`) with no password. A hidden network stays hidden, so turn that off from the dashboard or with the serial command `hidden off`.

Settings are saved on the device and survive reboots.

**Serial console** (115200 baud): `eco on|off`, `hidden on|off`, `stealth on|off`, `sd`,
`ssid <name>`, `pass [<password>]`, `wifi reset`. LoRa boards add `rns`
(status), `rns announce` and `rns op add|del <address>`; the watch adds
`touch flip` and `screen on`.

## LoRa and Reticulum (Heltec V4, T-Watch S3)

The LoRa boards run a [Reticulum](https://reticulum.network/) node
([microReticulum](https://github.com/attermann/microReticulum)) with an LXMF
address, so you can message the device from **Sideband**, **MeshChat** or
**NomadNet**: ask what it sees, change its modes, and receive its alerts,
with no Wi-Fi or phone signal.

**What you need:** a Reticulum client that can reach the device over LoRa,
for example Sideband connected to an RNode, or a Reticulum transport node with
an RNode interface. Its radio settings must match the device exactly. Default:
**915.000 MHz, 125 kHz bandwidth, SF8, coding rate 4/5, 17 dBm**. The
over-the-air framing is RNode-compatible.

> Use only a frequency and power that are legal where you are (915 MHz is the
> US/AU ISM band; Europe uses 868 MHz). Change them in the dashboard under
> **LoRa · Reticulum → Radio & announce settings**.

**Pairing:**

1. Open the dashboard. The **LoRa · Reticulum** section shows the device's LXMF address (Copy button; the watch can also show it as a QR code).
2. Add that address as a contact in your client, or wait for the device's announce (at boot after 15 s, then every 30 min by default; **Announce now** forces one).
3. Authorize yourself: when your client announces, it appears under **Heard nearby**; tap **Authorize**. You can also paste your address into **Authorize by address**. Up to 8 operators.
4. Send `help`.

Messages from anyone who isn't authorized are ignored. They get one short
"not authorized" reply at most every 10 minutes and appear under **Recently
refused**, so you can authorize them if they're yours. Commands are only
accepted with a valid signature from the operator's key.

**Commands:**

| Command | Reply / effect |
|---|---|
| `help` | the command list |
| `status` | uptime, nearby count, alerts, counts per device class, modes, battery |
| `alerts` | devices raising Following alerts |
| `trackers` · `surv` · `drones` | what's in range now |
| `nearby [n]` | the strongest *n* devices (default 8) |
| `info <id>` | details of one device; `<id>` is the end (or start) of its ID, e.g. `22:33` |
| `ignore <id>` · `unignore <id>` | same as the dashboard's Ignore |
| `moving on\|off` · `eco on\|off` | Moving mode and Eco mode |
| `stealth on\|off` | Status LED off / on (Heltec) |
| `notify on\|off` | push new Following alerts and new drones to you (on by default) |
| `report <minutes>\|off` | periodic status report |
| `ping` | `pong`, with your signal strength and SNR at the device |
| `announce` | re-announce the device |

Replies longer than one LoRa packet are split into several messages. Each
operator's alert, report and test settings are also in the dashboard. The
radio can be switched off from the dashboard (or the watch) when you don't
need it.

## T-Watch S3 touchscreen

Swipe left and right between pages; drag lists up and down; tap to open.

| Page | Shows |
|---|---|
| **Home** | clock, battery, Wi-Fi and LoRa status, the Following-alert banner and a count per device class. Tap a count to list those devices. |
| **Devices** | All / Trackers / Surveillance / Alerts list, strongest first. Tap a device for details, **Ignore**, or **Track**. |
| **Track** | a full-screen Geiger meter: signal gauge, history graph, and vibration ticks that speed up as you get closer. |
| **Drones** | Remote ID drones; tap for position, height, speed and the pilot's location and distance. |
| **LoRa** | LXMF address (and QR), radio status, last command, **Announce**, radio on/off. |
| **Settings** | Moving mode, Eco mode, alert vibration, brightness, screen timeout, Wi-Fi wake / reset, touch orientation. |

A new Following alert wakes the screen, vibrates and opens a pop-up with
**Track** and **Dismiss**; a new drone vibrates and shows a banner. The crown
button wakes the screen, and goes back to Home when it's already on. After
30 s idle the backlight dims; the crown or a touch brings it back (that
first press or touch only wakes it). The screen turns off after the
**Screen off after** setting (1, 2 or 5 min, or never). The clock
shows local time once the dashboard has been opened from a phone (it sends the
time and time zone), and the watch's RTC keeps it across reboots.

If taps land in the opposite corner, use **Settings → Touch orientation →
Flip** (the button sits in the middle of the row, so it works either way), or
the serial command `touch flip`.

## Configuration

Every tunable is in [`src/config.h`](src/config.h): scan timing, bucket size,
alert thresholds, Eco mode, default network settings and LoRa / Reticulum
defaults. Pins and per-board features are in [`src/board.h`](src/board.h).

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
├── board.h            pins and features per board
├── ble_scanner.*      passive NimBLE scanner
├── fingerprinter.*    advertisement parser and device classifier
├── persistence.*      device registry, time buckets, Following alerts
├── remote_id.*        drone Remote ID decoder
├── web_server.*       web server, WebSocket, firmware update
├── power.*            Wi-Fi network and Eco mode
├── sd_logger.*        SD card logging
├── battery.*          battery voltage (ADC divider or PMU)
├── lora_radio.*       SX1262 driver + Heltec front end (LoRa boards)
├── rns_node.*         Reticulum node, LXMF commands and alerts (LoRa boards)
├── lxmf.*             LXMF message format
├── oled_status.*      Heltec OLED status screen
├── board_twatch_s3.*  T-Watch power chip, vibration motor, RTC
└── watch_ui.*         T-Watch touchscreen UI
data/index.html        dashboard (embedded in the firmware)
```

## Releases

Pushing a version tag (`v*`) runs [`.github/workflows/release.yml`](.github/workflows/release.yml).
The workflow builds the firmware for every board and publishes a GitHub
release with these files per board (`<board>` = `xiao_esp32s3`, `heltec_v4`,
`twatch_s3`):

| File | Use |
|---|---|
| `ble-fingerprinter-vX.Y.Z-<board>-factory.bin` | Full image for a first install, flashed at `0x0` |
| `ble-fingerprinter-vX.Y.Z-<board>-firmware.bin` | App only, for Wi-Fi updates or flashing at `0x10000` |
| `...-<board>-bootloader.bin`, `...-<board>-partitions.bin`, `boot_app0.bin` | Individual parts, for manual flashing |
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
- LoRa: replies go out as single-packet (opportunistic) LXMF messages, so each is limited to about 240 characters and is split beyond that; there is no delivery retry. The device is a Reticulum endpoint, not a transport node, and it doesn't propagate messages for others.

## Guardrail: receive-only

The firmware never transmits on Bluetooth. Active scanning is off, and the
NimBLE peripheral, central and broadcaster roles are compiled out, so it
cannot connect to, advertise to, or interfere with any device. Its
transmitters are the Wi-Fi network that serves the dashboard and, on the LoRa
boards, the LoRa radio. That radio only sends Reticulum announces, replies to
authorized operators and the alerts they asked for, and it waits for a clear
channel before each transmission.
