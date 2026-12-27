#pragma once

// ---------------------------------------------------------------------------
// iBoost2MQTT - non-secret settings
//
// WiFi and MQTT credentials stay in config.h. Everything else you might want
// to tune lives here.
// ---------------------------------------------------------------------------

#define FW_VERSION "1.0.0"

// --- Radio ----------------------------------------------------------------
// Centre frequency in Hz. The iBoost+ nominal frequency is 868.300 MHz, but
// many CC1101 crystals are slightly off. m0wmt's board needed 868.350 MHz.
// If the LQI value is high (bad) or packets are missing, try:
//   868300000, 868325000, 868350000, 868375000, 868400000
#define RADIO_FREQ_HZ 868350000UL

// Pretend to be an iBoost Buddy and ask the main unit for its data.
// 1 = on (needed to get heating status and energy figures)
// 0 = listen only (you will only see the sender packets, no MQTT data)
#define ENABLE_BUDDY_POLLING 1

// Time between Buddy requests (milliseconds). One request is sent per
// interval and the five requests rotate (today, yesterday, 7 days, 28 days,
// total), so "today" is refreshed every 5 x this interval.
#define PING_IBOOST_UNIT_MS 10000

// Print every received frame as hex on the serial monitor (1 = on).
// Useful while bringing up the radio. Turn it off once things are working.
#define LOG_RAW_FRAMES 1

// --- Network --------------------------------------------------------------
#define HOSTNAME "iboost2mqtt"

// Leave empty ("") for no OTA password. Set one before putting this on a
// network you do not fully trust.
#define OTA_PASSWORD ""

// MQTT topic prefix. Topics are <prefix>/status, <prefix>/heating_w, ...
#define MQTT_TOPIC_PREFIX "iboost"

// POSIX timezone string (London, with daylight saving)
#define TIMEZONE "GMT0BST,M3.5.0/1,M10.5.0"

// --- OLED (0.66in 64x48, I2C) -------------------------------------------
// The firmware scans for the display at 0x3C then 0x3D, so no setting is
// needed for the address. I2C uses the ESP32 default pins:
//   SDA = GPIO 21, SCL = GPIO 22
#define OLED_CONTRAST 40          // 0-255. Low keeps the tiny panel from burning in.
#define OLED_PAGE_SECONDS 4       // How long each page is shown

// OLED pixels wear out, so the display is normally switched off.
// It cycles through the pages for this long after power-up (a check that the
// unit works), then goes completely dark.
#define OLED_STARTUP_SECONDS 60

// Pressing this button wakes the display for one pass through all the pages.
// GPIO 0 is the BOOT button on the ESP32 dev board (the one that is not EN).
// It is safe to use once the sketch is running.
#define OLED_BUTTON_PIN 0

// When the CC1101 does not answer at start-up, print a pin test report on the
// serial port (set to 0 once the radio works to save about a second at boot).
#define RADIO_PIN_TEST_ON_FAIL 1
