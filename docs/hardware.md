# Hardware

## Bill of materials

### Hub (1×)

| # | Part | Notes |
|---|---|---|
| 1 | ESP32-S3 N16R8 development board | 16 MB flash, 8 MB octal PSRAM |
| 2 | PCA9548A 8-channel I2C multiplexer board (HW-617) | address 0x70, one channel per station |
| 3 | 5× LED | hub status RGB LED (pin map below); one resistor per colour leg |
| 4 | J5019 HW-357 TP4056 charger + boost (DC-DC step-up) UPS module | LiPo charging and 5 V rail |
| 5 | 3.7 V LiPo battery (2000 mAh in the prototype) | |
| 6 | 1× DPST power switch | |
| 7 | 4× 10-pin JST connector pairs (male + female) | one per station |

### Station (4×)

| # | Part | Notes |
|---|---|---|
| 1 | 5 kg bar-type strain-gauge load cell | wires: E+ red, E- black, A- white, A+ green |
| 2 | HX711 amplifier board (XFW-HX711) | mounted next to the load cell |
| 3 | PN532 NFC/RFID module V3 (Elechouse), I2C mode | |
| 4 | 1× RGB LED | |
| 5 | 10-pin JST connector | ≈ 30 cm cable to the hub |
| 6 | 3D-printed base and platform | load cell bolted between base and platform |

## Pin map (ESP32-S3)

### I2C bus

| Signal | GPIO | Connected to |
|---|---|---|
| SDA | 8 | PCA9548A SDA |
| SCL | 9 | PCA9548A SCL |

Mux channel *n-1* serves station *n* (SD0/SC0 → station 1, …). All PN532 modules use address 0x24; the firmware enables exactly one channel at a time.

### Stations

| Station | Mux ch | HX711 DT | HX711 SCK | LED R | LED G | LED B |
|---|---|---|---|---|---|---|
| 1 | 0 | 4 | 5 | 6 | 7 | 15 |
| 2 | 1 | 16 | 17 | 18 | 10 | 11 |
| 3 | 2 | 12 | 13 | 14 | 21 | 47 |
| 4 | 3 | 39 | 40 | 41 | 42 | 1 |

### Hub LED

| Colour | GPIO | Note |
|---|---|---|
| R | 2 | |
| G | 38 | |
| B | 48 | |

GPIO19 and GPIO20 are the ESP32-S3's native USB D-/D+ pins and conflict with USB-CDC/JTAG, so they are deliberately **not** used for the hub LED. GPIO38/48 may also drive the on-board WS2812; it can flicker, which is harmless.

All LED legs need a 220–330 Ω series resistor. LEDs are driven with plain digital ON/OFF (no PWM) so no switching noise couples into the HX711 or I2C lines. If the LED common pin goes to 3.3 V instead of GND, set `LED_COMMON_ANODE = true`.

## Block diagram

```mermaid
flowchart LR
    BAT[LiPo 3.7 V] --> CHG[TP4056 + boost] --> V5[5 V rail]
    V5 --> ESP[ESP32-S3]
    ESP -- "I2C GPIO8/9" --> MUX[PCA9548A 0x70]
    MUX -- ch0 --> N1[Station 1\nPN532 0x24]
    MUX -- ch1 --> N2[Station 2\nPN532 0x24]
    MUX -- ch2 --> N3[Station 3\nPN532 0x24]
    MUX -- ch3 --> N4[Station 4\nPN532 0x24]
    ESP -- "DT/SCK x4" --> HX[HX711 x4 + load cells]
    ESP -- "GPIO" --> LED[RGB LEDs x5]
```

## Logic levels and power

These points caused real problems on the prototype, so check them on your build:

1. **ESP32-S3 GPIOs are 3.3 V only (not 5 V tolerant).** An HX711 powered from 5 V drives DT at 5 V. Power the HX711 from **3.3 V** (a 5 kg cell works fine), or divide DT (e.g. 2.2 kΩ in series + 3.3 kΩ to GND).
2. **I2C pull-ups must go to 3.3 V.** With power on, measure SDA and SCL: they must read ≈ 3.3 V. Power the PCA9548A from 3.3 V. A PN532 module may run from 5 V only if its own pull-ups still end at 3.3 V.
3. **Peak current.** Each PN532 draws roughly 100 mA with the RF field on, and WiFi adds 200–300 mA bursts. USB alone (≈ 500 mA) can brown out; the boot log prints the reset reason (`BROWNOUT` indicates a supply problem). Use a supply that can deliver ≥ 2 A on the 5 V rail, or verify the boost module under load.
4. **Local decoupling.** Add 100 µF + 100 nF at each station's power input.

## Layout and RF recommendations

- Keep the NFC antenna **3–5 cm away** from the load cell and HX711 wiring.
- Do **not** place a metal plate between the antenna and the jar's tag; plastic, wood or acrylic is fine.
- Stick the tag at the centre of the jar's base, directly above the antenna (read range ≈ 2–3 cm).
- The antenna must not touch the weighing platform, otherwise it takes part in the load path.
- Run I2C at **100 kHz** with 30 cm cables. Twisting SDA/SCL with GND helps.
- PN532 DIP switches: I2C mode (typically SW1 ON, SW2 OFF; confirm against the silkscreen of your module).
- The PCA9548A `RESET` pin must be high (or tied to a GPIO and set `PIN_MUX_RESET` in the firmware).

## Photos

| Overview | Hub inside | Station inside |
|---|---|---|
| ![](images/system-overview.jpeg) | ![](images/hub-inside.jpeg) | ![](images/node-inside.jpeg) |
