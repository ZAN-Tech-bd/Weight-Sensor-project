# Firmware

Single sketch, no external libraries: `firmware/hub_firmware/hub_firmware.ino`.

## Why it is designed this way

| Problem | Design answer |
|---|---|
| Four PN532 modules share I2C address 0x24 | PCA9548A mux; exactly one channel is enabled at any moment and verified by read-back; all channels off when idle |
| 13.56 MHz RF disturbs the µV load-cell signal | **time-division**: RF on only while one station is polled; weighing happens with all RF off |
| Library calls such as `readPassiveTargetID` can block forever | minimal built-in PN532 driver; every wait has a timeout |
| One faulty station must not stall the rest | failure counters, 3 s back-off, per-station recovery |
| HX711 powers down if SCK stays high > 60 µs | 24-bit read runs in a critical section; SCK idles low |
| PWM on LEDs couples noise into the HX711 | LEDs are digital ON/OFF only |

## Scheduler

```mermaid
flowchart LR
    A["NFC phase<br/>(per station: select ch, RF on,<br/>InListPassiveTarget, RF off)"] --> B["Weight phase 450 ms<br/>(all RF off, HX711 sampling,<br/>web + serial serviced)"]
    B --> C["Evaluate health, jar logic,<br/>API queue, status print"]
    C --> A
```

- One full cycle takes about 0.45–0.7 s.
- HX711 samples taken within 120 ms after the last RF activity are discarded (a conversion takes 100 ms at 10 SPS).
- The weight is the **median of the last 5 clean samples**; it is *stable* when their spread is ≤ 2 g (≤ 2000 counts if uncalibrated).
- Tag presence is debounced: a tag counts as removed after 2 consecutive misses.

## PN532 driver

Frames follow the PN532 user manual (preamble, length + checksum, TFI 0xD4, data checksum). Commands used: `GetFirmwareVersion` (0x02), `SAMConfiguration` (0x14), `RFConfiguration` (0x32: RF field and retries), `InListPassiveTarget` (0x4A, ISO14443A 106 kbps). The RF field is switched on before and off after each poll. After 3 consecutive failures the firmware runs I2C bus recovery (9 clock pulses + STOP), optionally resets the mux, and re-initialises the PN532.

## HX711

Channel A, gain 128, 10 SPS. A station counts as faulty if no valid sample arrives within 3 s. Saturated readings (±8388607) are ignored. Calibration is `grams = (raw - offset) / scale`, stored per station in NVS. `HX_INVERT` negates the raw value to correct a reversed load cell.

## Jar logic

| State change | Condition | Event |
|---|---|---|
| none → placed | weight ≥ `JAR_PLACE_G`, tag present, stable for `SESSION_STABLE_CYCLES` cycles | `PLACED` (UID, grams) |
| placed | stable weight differs from the last reported by ≥ `JAR_UPDATE_DELTA_G` | `UPDATED` |
| placed → none | weight < `JAR_REMOVE_G` for `JAR_REMOVE_CYCLES` cycles | `REMOVED` (last grams) |

The jar's UID is latched when it is placed, so a missed tag read while it stays on the station does not end the session.

## Status LED colours

| Colour | Meaning |
|---|---|
| blue | idle / ready |
| yellow | tag detected |
| green | tag + stable weight |
| magenta | weight present, no tag |
| red | hardware fault (NFC or HX711) |
| off | station disabled (`NODE_ENABLED = false`) |

The hub LED is green when all enabled stations are healthy, yellow when some are, red when none are, and blinks off briefly once per second as a heartbeat.

## Serial commands (115200 baud)

| Command | Purpose |
|---|---|
| `help` | list commands |
| `status` | detailed per-station state and counters |
| `scan` | I2C scan: upstream (expect 0x70) and each mux channel (expect 0x24) |
| `nfc [n]` | initialise a PN532 and print its firmware version |
| `hx [n]` | HX711 raw check: rate, noise, saturation |
| `noise <n>` | compare load-cell noise with RF off vs RF on (RF coupling test) |
| `tare [n\|all]` | zero the scale (platform empty) |
| `cal <n> <grams>` | set the scale factor with a known weight |
| `mode both\|nfc\|w` | run NFC + weight, NFC only, or weight only |
| `stream table\|json\|off` | serial output format |
| `led` | cycle all LEDs through R, G, B, white |
| `recover` | force I2C bus recovery |
| `reboot` | restart |

## Web interface

The ESP32 serves a single-page dashboard and a small JSON API:

| Endpoint | Description |
|---|---|
| `GET /` | dashboard |
| `GET /api` | full state as JSON |
| `GET /cmd?c=tare&n=<0-4>` | tare station *n* (`0` = all) |
| `GET /cmd?c=cal&n=<1-4>&g=<grams>` | calibrate with a known weight |
| `GET /cmd?c=mode&v=both\|nfc\|w` | change mode |

`/api` returns `up`, `cyc`, `mode`, `rssi`, `rec`, a `nodes` array (`n`, `nfc`, `tag`, `g`, `raw`, `st`, `hx`, `cal`, `ok`, `err`, `en`, `jar`, `jg`) and the latest events in `ev`.

> The dashboard has no authentication. Use it on a trusted network only.

## Persistent data

Per-station `offset` and `scale` are stored in flash under the NVS namespace `hub`. Re-tare and re-calibrate after changing `HX_INVERT`.
