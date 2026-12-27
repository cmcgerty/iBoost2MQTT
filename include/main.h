#pragma once

#include <Arduino.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// Logging straight to the serial port. The ESP-IDF ESP_LOGx macros were not
// printing with this PlatformIO platform version, so the firmware uses its own.
// Each .cpp file defines a static TAG string. LOGD is silent unless enabled.
#define LOGI(fmt, ...) Serial.printf("[I][%s] " fmt "\n", TAG, ##__VA_ARGS__)
#define LOGW(fmt, ...) Serial.printf("[W][%s] " fmt "\n", TAG, ##__VA_ARGS__)
#define LOGE(fmt, ...) Serial.printf("[E][%s] " fmt "\n", TAG, ##__VA_ARGS__)
#define LOGD(fmt, ...) do { } while (0)

// What the iBoost main unit says the water tank is doing
typedef enum {
    WT_UNKNOWN = 0,     // No reply from the main unit yet
    WT_OFF,             // Heating off
    WT_HEATING,         // Heating by solar
    WT_BOOST,           // Manual boost running
    WT_HOT              // Tank hot
} water_state_t;

// Latest known state, shared between the radio, network and display tasks.
// Always read it through status_get() and write it with the lock held
// (portENTER_CRITICAL(&g_status_mux) ... portEXIT_CRITICAL(&g_status_mux)).
typedef struct {
    // Link
    bool     wifi_ok;
    bool     mqtt_ok;
    char     ip[16];
    bool     address_valid;      // We have heard the sender and know its address
    uint32_t sender_pkt_count;   // Sender / Buddy frames heard
    uint32_t reply_count;        // 0x22 replies from the main unit decoded
    uint32_t bad_frame_count;    // Frames that were the wrong size or failed CRC
    uint32_t last_reply_ms;      // millis() of the last decoded reply
    uint8_t  lqi;                // Link quality, lower is better
    int16_t  rssi_dbm;

    // iBoost data
    water_state_t water;
    int16_t  heating_w;
    int32_t  grid_w;             // As seen by the iBoost clamp. + import, - export
    uint8_t  boost_minutes;
    bool     battery_known;
    bool     battery_ok;
    int32_t  today_wh;
    int32_t  yesterday_wh;
    int32_t  last7_wh;
    int32_t  last28_wh;
    int32_t  total_wh;
} ib_status_t;

extern portMUX_TYPE g_status_mux;
extern ib_status_t g_status;

// Copy the current state out under the lock
void status_get(ib_status_t *out);

// Text for a water state: "hot", "boost", "heating_solar", "off", "unknown"
const char *water_state_text(water_state_t s);
