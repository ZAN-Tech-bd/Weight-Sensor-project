# Weight Sensor Project — Smart Jar Shelf

An ESP32-S3 hub with up to four weighing stations. Every station reads the **NFC tag on a jar or bottle** and measures **how much it weighs**. Placing a jar on a station records *which jar* it is and *how heavy* it is; lifting it records its removal. Weight changes while the jar stays put (for example, someone scooping out contents) are tracked too.

![Two stations and the hub, with the live dashboard on the laptop](docs/images/system-overview.jpeg)

## How it works

1. A jar with an NFC sticker is placed on a station.
2. The PN532 reader under the platform reads the tag's UID.
3. The load cell measures the weight; the reading is accepted once it is stable.
4. The hub emits a `PLACED` event (UID + grams). While the jar stays, a weight change of 3 g or more emits `UPDATED`.
5. When the jar is lifted the hub emits `REMOVED` with the last stable weight.
6. Events show up on the web dashboard and the serial monitor, and can be POSTed to a backend database.

| Event | Trigger (defaults) |
|---|---|
| `PLACED` | weight ≥ 5 g, tag read, weight stable for 2 consecutive cycles |
| `UPDATED` | jar present and stable weight changed by ≥ 3 g |
| `REMOVED` | weight below 2 g for 2 consecutive cycles |

## Features

- **Conflict-free multi-sensor operation.** Four PN532 readers share the same I2C address (0x24), so a PCA9548A multiplexer exposes exactly one at a time.
- **Time-division scheduling.** The 13.56 MHz NFC field and the µV-level load-cell signal never run at the same time: the RF field is on only while a station is polled, then the hub measures weight with all RF switched off.
- **No blocking waits.** Every I2C wait has a timeout; a dead station is skipped and retried every 3 s without slowing the others.
- **Self-recovery.** Repeated I2C errors trigger bus recovery, an optional mux reset and a PN532 re-initialisation.
- **No external Arduino libraries.** Minimal PN532 I2C driver and HX711 bit-bang reader are built in.
- **Web dashboard** served by the ESP32 itself (`http://zanhub.local`), with tare, calibration and mode controls.
- **Pretty serial monitor** plus a built-in diagnostic command set (`scan`, `nfc`, `hx`, `noise`, …).
- **Persistent calibration** stored in flash (NVS).
- **Optional backend sync**: events are queued and POSTed as JSON to your API.

## Live dashboard

![ZAN Hub web dashboard](docs/images/dashboard.png)

Node cards show the weight, tag UID, saved jar, NFC / HX711 health and a status colour that mirrors the station LED (blue idle, yellow tag found, green tag + stable weight, magenta weight without tag, red fault).

## Hardware

| Hub | Station (×4) |
|---|---|
| ESP32-S3 N16R8 | 5 kg bar-type load cell + HX711 |
| PCA9548A (HW-617) I2C multiplexer | PN532 V3 NFC module (I2C mode) |
| TP4056 / HW-357 charger + boost module, LiPo battery, DPST switch | 1× RGB status LED |
| 5× LED (hub status) | 10-pin JST connector (≈30 cm cable to the hub) |

| Hub (inside) | Station (inside) |
|---|---|
| ![Hub internals](docs/images/hub-inside.jpeg) | ![Station internals](docs/images/node-inside.jpeg) |

Full bill of materials, pin map and wiring notes: **[docs/hardware.md](docs/hardware.md)**.

## Quick start

1. Install the Arduino IDE and the **esp32** board package (Arduino-ESP32 2.x or 3.x).
2. Copy `firmware/hub_firmware/secrets.example.h` to `firmware/hub_firmware/secrets.h` and enter your WiFi credentials.
3. Open `firmware/hub_firmware/hub_firmware.ino`, choose *ESP32S3 Dev Module*, and upload.
4. Open the serial monitor at **115200 baud**, type `help`.
5. Run the bring-up checks, then calibrate: `tare all`, then `cal 1 500` with a known 500 g weight on station 1 (repeat per station).
6. Browse to `http://zanhub.local` (or the IP printed on the serial monitor).

Details: **[docs/getting-started.md](docs/getting-started.md)**.

## Documentation

| Document | Contents |
|---|---|
| [docs/hardware.md](docs/hardware.md) | BOM, pin map, power, logic levels, wiring recommendations |
| [docs/getting-started.md](docs/getting-started.md) | Toolchain, configuration, bring-up checklist, calibration |
| [docs/firmware.md](docs/firmware.md) | Architecture, scheduler, jar logic, serial commands, web API |
| [docs/backend-api.md](docs/backend-api.md) | Event payload and a proposed PostgreSQL schema / Fastify endpoint |
| [docs/troubleshooting.md](docs/troubleshooting.md) | Symptoms, causes and fixes found while building the prototype |

## Project status

| Item | State |
|---|---|
| Stations 1 and 2: NFC + weight + dashboard | working on the prototype |
| Stations 3 and 4 | firmware ready (`NODE_ENABLED`), hardware not yet connected |
| Station and hub RGB LEDs | firmware ready, LEDs not yet wired |
| Backend (database + API) | event POST implemented in firmware; server not yet built |
| Final power design (battery + 5 V rail vs. 3.3 V logic) | to be verified, see [docs/hardware.md](docs/hardware.md) |

## Repository layout

```
.
├── README.md
├── firmware/hub_firmware/
│   ├── hub_firmware.ino        # complete firmware (no external libraries)
│   └── secrets.example.h       # copy to secrets.h (git-ignored)
└── docs/
    ├── hardware.md
    ├── getting-started.md
    ├── firmware.md
    ├── backend-api.md
    ├── troubleshooting.md
    └── images/
```

> Code comments in `hub_firmware.ino` are written in Bangla/English.

Maintained by [ZAN Tech](https://zantechbd.com).
