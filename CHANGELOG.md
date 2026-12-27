# Changelog

## 1.0.0 - 2026-12-27

First release. Monitor-only iBoost+ to MQTT bridge for ESP32 + CC1101 (868MHz).

- Decodes the iBoost sender (clamp) frames and, by polling like a Buddy, the main unit's replies.
- Publishes status, heating power, grid power, solar kWh and link quality to MQTT, plus a combined JSON `iboost/state`.
- Optional 0.66in OLED: cycles pages for 60 seconds after power-up, then switches off; the BOOT button shows the pages once.
- OTA updates, Last Will availability topic, radio pin-test diagnostics.
- Based on m0wmt/iBoostMonitor (MIT).
