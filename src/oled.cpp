// OLED status display for the 0.66in 64x48 I2C module (SSD1306, "Wemos D1 mini" style)
//
// The panel is tiny: with the 6x10 font it holds 4 lines of 10 characters.
// Each page shows one idea and the pages rotate every OLED_PAGE_SECONDS.
//
// OLED pixels wear out, so the display is off almost all of the time:
//   - for OLED_STARTUP_SECONDS after power-up the pages cycle (to check the
//     unit is working), then the panel is switched off completely;
//   - pressing the BOOT button (GPIO 0) wakes it for one pass through all the
//     pages, then it switches off again.
//
// If the picture is shifted or garbled, try a different U8g2 constructor for
// the display below, for example U8G2_SSD1306_64X48_ER_F_HW_I2C is the usual
// one for this module; some clones need U8G2_SSD1306_64X48_ER_1_HW_I2C.

#include <Arduino.h>
#include <Wire.h>
#include <U8g2lib.h>
#include "esp_log.h"
#include "main.h"
#include "settings.h"
#include "oled.h"

static const char *TAG = "OLED";

static U8G2_SSD1306_64X48_ER_F_HW_I2C u8g2(U8G2_R0, U8X8_PIN_NONE);

#define NUM_PAGES 4

static bool button_pressed(void) {
    return digitalRead(OLED_BUTTON_PIN) == LOW;      // BOOT button pulls GPIO 0 to GND
}

static bool i2c_device_present(uint8_t addr) {
    Wire.beginTransmission(addr);
    return Wire.endTransmission() == 0;
}

// Draw up to four lines of text
static void show(const char *l1, const char *l2, const char *l3, const char *l4) {
    u8g2.clearBuffer();
    u8g2.setFont(u8g2_font_6x10_tr);
    u8g2.drawStr(0, 10, l1);
    u8g2.drawStr(0, 22, l2);
    u8g2.drawStr(0, 34, l3);
    u8g2.drawStr(0, 46, l4);
    u8g2.sendBuffer();
}

static void page_status(const ib_status_t &s) {
    if (s.water == WT_UNKNOWN) {
        show("iBoost", "waiting", s.address_valid ? "for reply" : "for sender", "");
        return;
    }

    const char *state = "OFF";
    switch (s.water) {
        case WT_HEATING: state = "HEATING"; break;
        case WT_BOOST:   state = "BOOST";   break;
        case WT_HOT:     state = "HOT";     break;
        default:         state = "OFF";     break;
    }

    char watts[16];
    snprintf(watts, sizeof(watts), "%d W", (int)s.heating_w);

    show("iBoost", state, watts, s.battery_known ? (s.battery_ok ? "batt OK" : "batt LOW") : "");
}

static void page_energy(const ib_status_t &s) {
    if (s.reply_count == 0) {
        show("Solar kWh", "Today", "--", "");
        return;
    }
    char today[16], yday[16];
    snprintf(today, sizeof(today), "%.2f kWh", s.today_wh / 1000.0);
    snprintf(yday, sizeof(yday), "%.2f kWh", s.yesterday_wh / 1000.0);
    show("Today", today, "Yesterday", yday);
}

static void page_link(const ib_status_t &s) {
    char lqi[16], rssi[16], age[16];

    if (s.address_valid) {
        snprintf(lqi, sizeof(lqi), "LQI %u", (unsigned)s.lqi);
        snprintf(rssi, sizeof(rssi), "RSSI %d", (int)s.rssi_dbm);
    } else {
        snprintf(lqi, sizeof(lqi), "no sender");
        snprintf(rssi, sizeof(rssi), "heard yet");
    }

    if (s.reply_count == 0) {
        snprintf(age, sizeof(age), "no reply");
    } else {
        unsigned secs = (unsigned)((millis() - s.last_reply_ms) / 1000);
        if (secs < 600) snprintf(age, sizeof(age), "age %us", secs);
        else            snprintf(age, sizeof(age), "age %um", secs / 60);
    }

    show("Radio", lqi, rssi, age);
}

static void page_network(const ib_status_t &s) {
    // Show only the last two parts of the IP address so it fits on the line
    const char *tail = s.ip;
    int dots = 0;
    for (int i = (int)strlen(s.ip) - 1; i >= 0; i--) {
        if (s.ip[i] == '.' && ++dots == 2) {
            tail = &s.ip[i];
            break;
        }
    }

    show(s.wifi_ok ? "WiFi OK" : "WiFi down",
         s.mqtt_ok ? "MQTT OK" : "MQTT down",
         s.wifi_ok ? "IP" : "",
         s.wifi_ok ? tail : "");
}

static void draw_page(unsigned page) {
    ib_status_t s;
    status_get(&s);
    switch (page % NUM_PAGES) {
        case 0:  page_status(s);  break;
        case 1:  page_energy(s);  break;
        case 2:  page_link(s);    break;
        default: page_network(s); break;
    }
}

static void oled_task(void *parameter) {
    pinMode(OLED_BUTTON_PIN, INPUT_PULLUP);
    Wire.begin();                       // ESP32 default pins: SDA 21, SCL 22

    uint8_t addr = 0;
    if (i2c_device_present(0x3C))       addr = 0x3C;
    else if (i2c_device_present(0x3D))  addr = 0x3D;

    if (addr == 0) {
        LOGW("No OLED found at 0x3C or 0x3D, display disabled");
        vTaskDelete(NULL);
        return;
    }
    LOGI("OLED found at 0x%02X", addr);

    u8g2.setI2CAddress(addr << 1);      // U8g2 wants the 8 bit form
    u8g2.begin();
    u8g2.setContrast(OLED_CONTRAST);
    u8g2.setPowerSave(0);

    show("iBoost", "2MQTT", FW_VERSION, "starting");
    vTaskDelay(2000 / portTICK_PERIOD_MS);

    // Cycling pages: runs for the start-up period, then once per button press.
    bool     active      = true;
    uint32_t active_ms   = millis();
    uint32_t active_len  = OLED_STARTUP_SECONDS * 1000UL;
    uint32_t last_draw   = 0;
    uint32_t last_press  = 0;

    for (;;) {
        uint32_t now = millis();

        if (active) {
            if (now - active_ms >= active_len) {
                // Time is up: blank the panel and switch the controller off
                u8g2.clearBuffer();
                u8g2.sendBuffer();
                u8g2.setPowerSave(1);
                active = false;
                LOGI("OLED off. Press the BOOT button to show the status pages");
            } else if (now - last_draw >= 500) {
                last_draw = now;
                draw_page((now - active_ms) / 1000 / OLED_PAGE_SECONDS);
            }
        } else if (button_pressed() && now - last_press > 300) {
            // Start one pass through every page
            last_press = now;
            active     = true;
            active_ms  = now;
            active_len = (uint32_t)NUM_PAGES * OLED_PAGE_SECONDS * 1000UL;
            last_draw  = 0;
            u8g2.setPowerSave(0);
            draw_page(0);
            last_draw = now;
        }

        vTaskDelay(50 / portTICK_PERIOD_MS);
    }
}

void oled_start(void) {
    // Core 0, low priority. The radio and network tasks stay on core 1.
    BaseType_t ok = xTaskCreatePinnedToCore(oled_task, "oled_task", 6144, NULL, tskIDLE_PRIORITY, NULL, 0);
    if (ok != pdPASS) {
        LOGE("Failed to create oled_task");
    }
}
