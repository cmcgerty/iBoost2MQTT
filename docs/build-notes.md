# iBoost2MQTT - build and troubleshooting notes

Based on m0wmt/iBoostMonitor (MIT licence). See `LICENSE`.

## Wiring

Everything runs at 3.3V. Do not power the CC1101 from 5V.

A diagram of the same wiring is in `wiring-diagram.png` (and `.svg`).

| CC1101 pin (as printed on the board) | ESP32 pin | Note |
| --- | --- | --- |
| VCC | 3V3 | |
| GND | GND | use a GND pin on the left header |
| MOSI | GPIO 23 | |
| SCLK | GPIO 18 | SPI clock (not the same as I2C SCL) |
| MISO | GPIO 19 | |
| CSN | GPIO 5 | chip select |
| GDO0, GDO2 | not connected | the firmware does not use them |

| OLED pin (as printed on the board) | ESP32 pin | Note |
| --- | --- | --- |
| 3V3 | 3V3 | the shield runs from 3.3V, leave the 5V pin unused |
| GND | GND | |
| D2 (this is SDA) | GPIO 21 | default I2C data pin |
| D1 (this is SCL) | GPIO 22 | default I2C clock pin |

The board has no SDA/SCL labels because it is a D1 Mini shield; the standard D1 Mini mapping is D2 = SDA and D1 = SCL. If the serial log says no OLED was found, swap those two wires. All other header pins (TX, RX, D0, D3 to D8, A0, RST) stay unconnected. The I2C address select pads are marked 0X3C and 0X3D; the firmware scans for both.

Solder the 868MHz antenna onto the CC1101 board before powering it, since transmitting without an antenna can damage the radio.

## Files you edit

| File | What for |
| --- | --- |
| `include/config.h` | WiFi and MQTT credentials (never commit this file; it is in `.gitignore`) |
| `include/settings.h` | Radio frequency, Buddy polling on/off, hostname, OTA password, topic prefix, display options |

## First run checklist

1. Copy `include/config_example.h` to `include/config.h` and fill in your WiFi and MQTT details.
2. Build and upload over USB, then open the serial monitor at 115200 baud and press the ESP32's EN button.
3. The log should show, in order: `CC1101 probe: part 0x00, version 0x14`, `CC1101 set up at 868350000 Hz`, `OLED found at 0x3C` (or 0x3D), `Connected to WiFi`, `Connected to MQTT`.
4. Within a minute or two you should see `RX len=44 ...` lines (frames from the sender clamp) and `iBoost address set to ....`.
5. A few seconds later the log should show `Sent Buddy request 0xca` followed by `iBoost reply ...` lines.
6. Check MQTT: subscribe to `iboost/#`.
7. Over-the-air updates and the network hostname use `iboost2mqtt` (`iboost2mqtt.local`).

## Troubleshooting

| What you see | Likely cause |
| --- | --- |
| `WiFi connection failed, status 1` | Network name not found. Wrong SSID, or a 5GHz-only network (the ESP32 only uses 2.4GHz). |
| `WiFi connection failed, status 4` | Wrong password, or the router rejected the device. |
| `CC1101 is not answering` followed by a pin test report | Radio not powered, or a wire on the wrong pin. The report says which assignment of GPIO 5, 18, 19 and 23 makes the chip answer. A version of `0x14` or `0x04` means the chip is talking. |
| Radio answers but no `RX len=44` lines | Out of range, wrong band (the module must be the 868MHz version, with the antenna soldered on), or a frequency offset: try `RADIO_FREQ_HZ` values from 868300000 to 868400000 in 25kHz steps and watch the LQI (lower is better). |
| `Main unit frame for xxxx ignored` or `Short main unit frame` | The reply did not come from your iBoost (a neighbour's), or it is shorter than expected (the decoder expects at least 29 bytes; real replies are 37). |
| OLED blank | Check 3V3, GND, D2 to GPIO 21 and D1 to GPIO 22. If the picture is shifted, see the display constructor note in `src/oled.cpp`. |
| Upload fails at "Connecting..." | Hold the board's BOOT button until the upload starts. |

If you have a real iBoost Buddy display, set `ENABLE_BUDDY_POLLING` to `0` in `settings.h` so the two do not both poll the main unit.

## MQTT topics (prefix `iboost`)

| Topic | Content |
| --- | --- |
| `iboost/availability` | `online` / `offline` (retained, offline is the Last Will) |
| `iboost/info` | firmware version, IP, frequency (retained) |
| `iboost/status` | `off`, `heating_solar`, `boost`, `hot` |
| `iboost/heating_w` | heating power, watts |
| `iboost/grid_w` | grid power as the iBoost clamp sees it, + import / - export |
| `iboost/sender_battery` | `ok` / `low` |
| `iboost/solar_kwh_today` | solar energy used for water today, kWh |
| `iboost/lqi`, `iboost/rssi_dbm` | radio link quality |
| `iboost/last_packet` | Unix time of the last reply from the main unit |
| `iboost/state` | all of the above plus yesterday, 7 day, 28 day and total kWh as JSON |
