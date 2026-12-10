# Troubleshooting

Problems met while building the prototype, with the checks that found them.

| Symptom | Likely cause | Check / fix |
|---|---|---|
| Only one NFC reader works, the others never respond | more than one mux channel enabled, a blocking read, or I2C levels out of spec | use this firmware (one channel at a time, timeouts); run `scan` and `nfc` |
| `NFC DOWN (0/n)` on one station, others fine | PN532 not in I2C mode, loose SDA/SCL/VCC, bad module | compare the DIP switches with a working station; swap the PN532 modules between stations to see whether the fault follows the module or the channel |
| `mux select FAIL`, `busRec` keeps increasing | SDA/SCL at 5 V, PCA9548A at 5 V with 3.3 V ESP32 signals, `RESET` floating, address pins | measure SDA/SCL (≈ 3.3 V); power the PCA9548A from 3.3 V; check `RESET` and A0–A2 |
| Weight jumps when a reader is active | RF coupling into the load cell | `noise <n>`; move antenna and HX711 wiring apart, keep the time-division scheduler |
| Weight readings drift or jump, random resets | supply droop from RF + WiFi on a weak supply | read "Reset reason" at boot (`BROWNOUT`); use a 2 A supply, add 100 µF + 100 nF per station |
| `hx` shows `NO DATA` | HX711 unpowered, DT/SCK swapped or loose | check power and wiring; `DT` should be pulled low when ready |
| `hx` shows `SATURATED` | E+/E-/A+/A- miswired or a loose load-cell wire | recheck the colour code (E+ red, E- black, A- white, A+ green) |
| Weight is negative | load cell mounted the other way round | set the station's entry in `HX_INVERT` to `true`, then `tare` and `cal` again |
| Many `UPDATED` events for a jar that did not move | noise above `JAR_UPDATE_DELTA_G`, or the jar is touched | `hx <n>` / `noise <n>`; raise `JAR_UPDATE_DELTA_G` (for example 10 g) |
| Weight shown but no tag and no event | tag missing, off-centre or too far from the antenna | place the tag at the jar base centre, ≤ 2–3 cm above the antenna |
| No `PLACED` event ever | station not calibrated | `tare all`, then `cal <n> <grams>` |
| USB serial disappears / hub LED does nothing | hub LED on GPIO19/20 (native USB pins) | use GPIO38/48 as in the default pin map |
| Dashboard not reachable at `zanhub.local` | mDNS not supported by the client network | use the IP printed on the serial monitor, or join the `AP_SSID` hotspot and open `192.168.4.1` |
