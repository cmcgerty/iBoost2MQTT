# iBoost2MQTT

A small ESP32 + CC1101 unit that listens to a **Marlec Solar iBoost+** hot water controller on 868MHz and publishes what it sees to **MQTT**. Use it to feed Home Assistant, Node-RED, EmonCMS or anything else that reads MQTT.

![iBoost2MQTT](docs/iBoost2MQTT.jpg)

It is **monitor only**. It never pretends to be the iBoost's clamp sender and never changes the iBoost's settings. It does ask the main unit for its figures, the same way an iBoost Buddy display does (see the note on Buddy polling below).

Based on [m0wmt/iBoostMonitor](https://github.com/m0wmt/iBoostMonitor). This version drops the TFT display and LEDs and adds a small OLED, over-the-air updates and a status-only MQTT interface.

## What you get

| MQTT topic (prefix `iboost`) | Content |
| --- | --- |
| `iboost/status` | `off`, `heating_solar`, `boost` or `hot` |
| `iboost/heating_w` | power going to the immersion heater, W |
| `iboost/grid_w` | grid power seen by the iBoost clamp, W (+ import, - export) |
| `iboost/solar_kwh_today` | solar energy used for water today, kWh |
| `iboost/sender_battery` | `ok` or `low` (the clamp's battery) |
| `iboost/lqi`, `iboost/rssi_dbm` | radio link quality |
| `iboost/last_packet` | Unix time of the last reply from the main unit |
| `iboost/state` | everything above plus yesterday, 7 day, 28 day and total kWh, as one JSON message |
| `iboost/availability` | `online` / `offline` (retained, offline is the Last Will) |
| `iboost/info` | firmware version, IP address, frequency (retained) |

Example `iboost/state`:

```json
{"status":"heating_solar","heating_w":2850,"grid_w":-35,"boost_min":0,"battery":"ok",
 "today_kwh":4.2,"yesterday_kwh":6.1,"last7_kwh":31.5,"last28_kwh":120.4,"total_kwh":1832.9,
 "lqi":3,"rssi_dbm":-64,"ts":1798380000,"uptime_s":5230}
```

`grid_w` is estimated from the clamp's raw reading using a scale factor (`MAGIC_NUMBER` in `main.cpp`). In testing it stayed within 100 to 150W of a separate inverter's grid power reading, which is fine for trends but not for billing.

## Hardware

- ESP32-WROOM-32 dev board
- CC1101 868MHz module (the 868/915 board, with the antenna soldered on)
- Optional: 0.66in 64x48 OLED shield for the Wemos D1 Mini (SSD1306, I2C 0x3C or 0x3D). To protect the panel from pixel wear it cycles its pages for 60 seconds after power-up, then switches off. Press the board's BOOT button (the one that is not EN) to show the pages once.
- A 5V USB supply

Everything runs at 3.3V. Wiring:

| CC1101 | ESP32 |
| --- | --- |
| VCC | 3V3 |
| GND | GND |
| MOSI | GPIO 23 |
| SCLK | GPIO 18 |
| MISO | GPIO 19 |
| CSN | GPIO 5 |
| GDO0, GDO2 | not connected |

| OLED | ESP32 |
| --- | --- |
| 3V3 | 3V3 |
| GND | GND |
| D2 (SDA) | GPIO 21 |
| D1 (SCL) | GPIO 22 |

![Wiring diagram](docs/wiring-diagram.png)

Do not power the radio from 5V, and do not transmit without the antenna fitted.

## Build and flash

1. Install [VS Code](https://code.visualstudio.com/) with the [PlatformIO IDE](https://platformio.org/) extension, and open this folder.
2. Copy `include/config_example.h` to `include/config.h` and fill in your WiFi and MQTT details. `config.h` is in `.gitignore` and must never be committed.
3. Review `include/settings.h`. The defaults work for most people.
4. Upload over USB (PlatformIO: Upload), then open the serial monitor at 115200 baud.
5. Later updates can go over WiFi: `pio run -e esp32wroom32_ota -t upload` (hostname `iboost2mqtt.local`).

The plain Upload command builds only the USB environment. The OTA environment is run on request.

## Settings

Everything you might tune is in `include/settings.h`:

- `RADIO_FREQ_HZ`: nominal iBoost frequency is 868.300MHz, but cheap CC1101 crystals drift. If packets are missing or LQI is high, try 868300000 up to 868400000 in 25kHz steps. The default is 868350000.
- `ENABLE_BUDDY_POLLING`: ask the main unit for its data every `PING_IBOOST_UNIT_MS`. Needed for `status`, `heating_w`, `grid_w` and the kWh figures. Set it to 0 to listen to the clamp only. If you already own a Buddy display, leave this at 0, or at least test with both attached, as two Buddies polling one main unit may confuse it.
- `MQTT_TOPIC_PREFIX`, `HOSTNAME`, `OTA_PASSWORD`, `TIMEZONE`.
- `OLED_STARTUP_SECONDS`, `OLED_PAGE_SECONDS`, `OLED_BUTTON_PIN`: how long the OLED stays on after power-up, how long each page shows, and which button wakes it.
- `LOG_RAW_FRAMES`: print every frame in hex on the serial port. Turn it off once things work.

The firmware locks on to the first clamp it hears and ignores replies from other iBoost units, so a neighbour's system will not be mixed in.

## Troubleshooting

See [docs/build-notes.md](docs/build-notes.md) for the first-run checklist and a table of common faults. In short, the serial log should show the CC1101 probe returning version `0x14`, then WiFi and MQTT connecting, then `RX len=44` lines from the clamp, then Buddy replies from the main unit. If the radio does not answer, the firmware prints a pin test report that says which wiring assignment does work, and then carries on with WiFi and MQTT so you can still reach it over the network.

Two things that cost real time during development, noted here for anyone on a newer ESP32 Arduino core:

- `ESP_LOGx` macros can be silent, so the firmware uses its own `LOGx` macros that print to `Serial`.
- Calling `pinMode()` on the MISO pin after `SPI.begin()` detaches it from the SPI peripheral. The firmware sets it first.

## Protocol notes

`docs/protocol/` holds captured frames and notes. In brief: frames are tagged by byte 2: `0x01` is the clamp (44 bytes), `0x21` a Buddy request, `0x22` the main unit's reply (37 bytes). The request code is at byte 24 (`CA` to `CE`). In a reply, heating power is the int16 at byte 16, grid power the int32 at byte 18, and today's saved energy is at byte 25.

## Credits

This project exists because of other people's work:

- [m0wmt/iBoostMonitor](https://github.com/m0wmt/iBoostMonitor): the project this is based on (MIT).
- [JNSwanson/ESP-Home-iBoost](https://github.com/JNSwanson/ESP-Home-iBoost): ESPHome implementation and the radio library approach.
- [David Crocker's protocol analysis](https://miscsolutions.wordpress.com/2022/10/02/home-energy-management-system-part-2-hacking-the-iboost-protocol/).
- [rtl_433 issue 1739](https://github.com/merbanan/rtl_433/issues/1739): the original decode of the iBoost radio protocol.
- The CC1101 library (`src/CC1101_RFx.cpp`, `include/CC1101_RFx.h`) comes from elechouse, with updates by Simon Monk and Panagiotis Karagiannis (MIT). Their notices are kept in the file headers.

## Disclaimer

Not affiliated with or endorsed by Marlec. iBoost is their trademark. Use at your own risk: this is hobby software that talks to mains-connected equipment, though only by listening and by sending the same status requests a Buddy does.

## Licence

MIT, see [LICENSE](LICENSE).
