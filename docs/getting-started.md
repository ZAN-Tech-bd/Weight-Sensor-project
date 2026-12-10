# Getting started

## 1. Toolchain

- Arduino IDE 2.x with the **esp32** board package (Arduino-ESP32 2.x or 3.x).
- Suggested board settings for an ESP32-S3 N16R8 dev board: *ESP32S3 Dev Module*, Flash Size 16 MB, PSRAM *OPI PSRAM*, USB CDC On Boot *Disabled* when you use the UART USB port (enable it only when using the native USB port).
- No additional libraries are required (`Wire`, `Preferences`, `WiFi`, `WebServer`, `ESPmDNS`, `HTTPClient` ship with the core).

## 2. Configure

```
firmware/hub_firmware/secrets.example.h  ->  firmware/hub_firmware/secrets.h
```

Fill in `WIFI_SSID`, `WIFI_PASS` and the fallback hotspot credentials. `secrets.h` is git-ignored.

Key options at the top of `hub_firmware.ino`:

| Constant | Default | Meaning |
|---|---|---|
| `NODE_ENABLED[4]` | `{true, true, false, false}` | which stations are physically connected |
| `HX_INVERT[4]` | `{true, true, true, true}` | flip the sign if a load cell is mounted the other way round (re-tare and re-calibrate after changing) |
| `LED_COMMON_ANODE` | `false` | `true` if the RGB common pin goes to 3.3 V |
| `HUB_R / HUB_G / HUB_B` | 2 / 38 / 48 | hub LED pins |
| `WEIGHT_PHASE_MS` | 450 | RF-off weighing window per cycle |
| `JAR_PLACE_G / JAR_REMOVE_G` | 5 / 2 | placement and removal thresholds (g) |
| `JAR_UPDATE_DELTA_G` | 3 | weight change that raises `UPDATED` |
| `API_URL` | `""` | backend endpoint; empty disables HTTP sync |
| `DEVICE_ID` | `zan-hub-1` | identifies this hub in event payloads |

## 3. Upload and open the serial monitor

Baud rate **115200**. Every ~2 s a status table is printed:

```
--- up 42s | mode BOTH | cycle 610ms | 192.168.0.112 | busRec 0 ---
 #  NFC   TAG UID               WEIGHT(g)  STABLE  HX    NFC ok/err
 1  OK    04A1B2C3             125.3      yes     OK    37/0
 2  OK    -                    0.0        yes     OK    37/0
 3  (not connected)
 4  (not connected)
```

Tag and jar events are printed immediately as `[EVT] ...` lines. Type `help` for all commands.

## 4. Bring-up checklist (run in this order)

| Step | Action | Expected |
|---|---|---|
| 0 | Power on, measure SDA, SCL (and HX711 DT) | ≈ 3.3 V |
| 1 | Read the boot log "Reset reason" | `POWERON` (not `BROWNOUT`) |
| 2 | `led` | each LED shows R, G, B, white in turn |
| 3 | `scan` | upstream bus: only `0x70`; each connected channel: `0x70` + `0x24` |
| 4 | `nfc` | every connected station prints `PN532 OK` |
| 5 | `hx` | ≈ 10 SPS and `[OK]` per station, no `SATURATED` |
| 6 | `noise 1` … | small shift between RF OFF and RF ON; otherwise move the antenna or cable away from the load cell |
| 7 | `tare all`, then `cal <n> <grams>` | calibration stored |
| 8 | `mode nfc`, `mode w`, then `mode both` | each part works alone, then together |
| 9 | Let it run ≥ 30 min, then `status` | `err` and `busRecover` ≈ 0 |

## 5. Calibration

With the platform **empty**:

```
tare all
```

Place a known weight (for example 500 g) on a station:

```
cal 1 500
```

Repeat for every station. Values are saved in flash and survive reboots. The same actions exist as **Tare** and **Calibrate** buttons on the dashboard. Until a station is calibrated, the dashboard shows raw counts and no `PLACED` events are produced.

## 6. Dashboard

Browse to `http://zanhub.local` (or the printed IP). If the configured WiFi cannot be joined within 10 s, the hub opens a hotspot (`AP_SSID`) and the dashboard is at `http://192.168.4.1`.
