// iBoost2MQTT
//
// Listens to the Solar iBoost+ over a CC1101 868MHz radio and publishes its
// status to MQTT. Based on m0wmt/iBoostMonitor (MIT licence), with the TFT
// screen and LEDs removed and a small OLED, OTA updates, an MQTT Last Will
// and per-value topics added.
//
// Tasks
//   network_task   WiFi + MQTT keep-alive + OTA   (core 1)
//   receive task   reads frames from the CC1101   (core 1)
//   transmit task  asks the main unit for data like an iBoost Buddy (core 1)
//   oled_task      draws the display              (core 0, see oled.cpp)

#include <WiFi.h>
#include <ArduinoOTA.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <time.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "main.h"
#include "settings.h"
#include "config.h"
#include "oled.h"
#include "CC1101_RFx.h"

// ESP32 Wroom 32 wiring: SCK = 18; MISO = 19; MOSI = 23; CSN = 5.
// GDO0 and GDO2 are not used by this firmware, leave them unconnected.
#define SS_PIN 5
#define SCK_PIN 18
#define MISO_PIN 19
#define MOSI_PIN 23

#define MAGIC_NUMBER 380    // value used to convert the iBoost grid value to watts

#ifndef SNTP_TIME_SERVER
#define SNTP_TIME_SERVER "pool.ntp.org"
#endif

// Codes for the various requests and responses
enum {
    SAVED_TODAY     = 0xCA,
    SAVED_YESTERDAY = 0xCB,
    SAVED_LAST_7    = 0xCC,
    SAVED_LAST_28   = 0xCD,
    SAVED_TOTAL     = 0xCE
};

static const char *TAG = "MAIN";

CC1101 radio(SS_PIN, MISO_PIN);

WiFiClient wifi_client;
PubSubClient mqtt_client(MQTT_SERVER, MQTT_PORT, wifi_client);

static SemaphoreHandle_t mqtt_semaphore;    // only one task may use mqtt_client at a time
static SemaphoreHandle_t radio_semaphore;   // only one task may use the radio at a time

// Shared state (see main.h)
portMUX_TYPE g_status_mux = portMUX_INITIALIZER_UNLOCKED;
ib_status_t g_status;

// Address of the iBoost sender we heard (protected by g_status_mux)
static uint8_t s_addr[2] = {0, 0};

/* Function prototypes */
static void network_task(void *parameter);
static void receive_packet_task(void *parameter);
static void transmit_packet_task(void *parameter);
static void radio_setup(void);
static bool radio_probe(void);
static void radio_pin_test(void);
extern bool cc1101_miso_timeout;     // set in CC1101_RFx.cpp
static bool radio_ok = false;        // false when the CC1101 does not answer
static void connect_to_wifi(void);
static void connect_to_mqtt(void);
static void start_ota(void);

/* ------------------------------------------------------------------------ */
/* Shared state helpers                                                      */
/* ------------------------------------------------------------------------ */

void status_get(ib_status_t *out) {
    portENTER_CRITICAL(&g_status_mux);
    *out = g_status;
    portEXIT_CRITICAL(&g_status_mux);
}

const char *water_state_text(water_state_t s) {
    switch (s) {
        case WT_OFF:     return "off";
        case WT_HEATING: return "heating_solar";
        case WT_BOOST:   return "boost";
        case WT_HOT:     return "hot";
        default:         return "unknown";
    }
}

static void status_set_net(bool wifi, bool mqtt, const char *ip) {
    portENTER_CRITICAL(&g_status_mux);
    g_status.wifi_ok = wifi;
    g_status.mqtt_ok = mqtt;
    strncpy(g_status.ip, ip, sizeof(g_status.ip) - 1);
    g_status.ip[sizeof(g_status.ip) - 1] = '\0';
    portEXIT_CRITICAL(&g_status_mux);
}

static bool time_valid(void) {
    return time(nullptr) > 1700000000;     // later than Nov 2023 means NTP has set the clock
}

/* ------------------------------------------------------------------------ */
/* Setup                                                                     */
/* ------------------------------------------------------------------------ */

void setup() {
    Serial.begin(115200);
    delay(200);

    LOGI("[APP] iBoost2MQTT %s starting", FW_VERSION);
    LOGI("[APP] Free memory: %u bytes", (unsigned)esp_get_free_heap_size());

    memset(&g_status, 0, sizeof(g_status));
    g_status.lqi = 255;
    g_status.water = WT_UNKNOWN;

    mqtt_semaphore  = xSemaphoreCreateMutex();
    radio_semaphore = xSemaphoreCreateMutex();
    if (mqtt_semaphore == NULL || radio_semaphore == NULL) {
        LOGE("Failed to create semaphores");
    }

    oled_start();       // shows a splash straight away, carries on if no display is fitted

    // MISO must be set up as an input BEFORE the SPI bus is started. With newer ESP32
    // Arduino versions, calling pinMode() on a pin after SPI.begin() detaches it from the
    // SPI peripheral, and the radio then reads back all zeros (v006/v007 hardware test).
    pinMode(MISO_PIN, INPUT);
    SPI.begin(SCK_PIN, MISO_PIN, MOSI_PIN, -1);     // -1: CSN (GPIO 5) is driven by hand
    LOGI("SPI OK");

    radio_ok = radio_probe();
    if (radio_ok) {
        radio_setup();
        radio.setRXstate();         // Listen for RF packets
    }

    BaseType_t ok;

    ok = xTaskCreatePinnedToCore(network_task, "network_task", 8192, NULL, 1, NULL, 1);
    if (ok != pdPASS) LOGE("Failed to create network_task");

    if (radio_ok) {
        ok = xTaskCreatePinnedToCore(receive_packet_task, "receive_packet_task", 6144, NULL, 3, NULL, 1);
        if (ok != pdPASS) LOGE("Failed to create receive_packet_task");
    }

#if ENABLE_BUDDY_POLLING
    if (radio_ok) {
        ok = xTaskCreatePinnedToCore(transmit_packet_task, "transmit_packet_task", 4096, NULL, 3, NULL, 1);
        if (ok != pdPASS) LOGE("Failed to create transmit_packet_task");
    }
#else
    LOGI("Buddy polling disabled (ENABLE_BUDDY_POLLING = 0): listening only");
#endif
}

/**
 * @brief Main loop, nothing happens here, everything is in tasks.
 */
void loop(void) {
    delay(1000);
}

/* ------------------------------------------------------------------------ */
/* Network: WiFi, MQTT, OTA                                                  */
/* ------------------------------------------------------------------------ */

static bool mqtt_is_connected(void) {
    xSemaphoreTake(mqtt_semaphore, portMAX_DELAY);
    bool up = mqtt_client.connected();
    xSemaphoreGive(mqtt_semaphore);
    return up;
}

static void refresh_net_status(bool wifi_up) {
    static bool last_wifi = false;
    static bool last_mqtt = false;

    bool mqtt_up = wifi_up && mqtt_is_connected();
    if (wifi_up != last_wifi || mqtt_up != last_mqtt) {
        String ip = wifi_up ? WiFi.localIP().toString() : String("");
        status_set_net(wifi_up, mqtt_up, ip.c_str());
        last_wifi = wifi_up;
        last_mqtt = mqtt_up;
    }
}

/**
 * @brief Keeps WiFi, the MQTT connection and OTA alive.
 */
static void network_task(void *parameter) {
    bool ota_started = false;

    // These settings must be set before an MQTT connection is made
    mqtt_client.setKeepAlive(30);
    mqtt_client.setBufferSize(512);
    mqtt_client.setSocketTimeout(15);

    for (;;) {
        bool wifi_up = (WiFi.status() == WL_CONNECTED);

        if (!wifi_up) {
            refresh_net_status(false);
            connect_to_wifi();
            wifi_up = (WiFi.status() == WL_CONNECTED);
        }

        if (wifi_up) {
            if (!ota_started) {
                start_ota();
                ota_started = true;
            }

            xSemaphoreTake(mqtt_semaphore, portMAX_DELAY);
            bool up = mqtt_client.connected();
            if (up) {
                mqtt_client.loop();
            }
            xSemaphoreGive(mqtt_semaphore);

            if (!up) {
                connect_to_mqtt();
            }
        }

        refresh_net_status(wifi_up);

        if (ota_started) {
            ArduinoOTA.handle();
        }

        vTaskDelay(10 / portTICK_PERIOD_MS);
    }
}

static void connect_to_wifi(void) {
    LOGI("Connecting to WiFi network \"%s\"", SSID);

    WiFi.mode(WIFI_STA);
    WiFi.setHostname(HOSTNAME);
    WiFi.disconnect();
    WiFi.begin(SSID, WIFI_PASSWORD);

    uint32_t start = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - start) < 20000) {
        vTaskDelay(500 / portTICK_PERIOD_MS);
    }

    if (WiFi.status() == WL_CONNECTED) {
        String ip = WiFi.localIP().toString();
        LOGI("Connected to WiFi, IP address %s", ip.c_str());
        // Sets the timezone and starts the NTP client
        configTzTime(TIMEZONE, SNTP_TIME_SERVER);
    } else {
        LOGW("WiFi connection failed, status %d (1 = network not found, 4 = connect failed, 6 = disconnected), will retry", (int)WiFi.status());
        WiFi.disconnect();
        vTaskDelay(5000 / portTICK_PERIOD_MS);
    }
}

static bool pub(const char *sub_topic, const char *payload, bool retain = false) {
    char topic[48];
    snprintf(topic, sizeof(topic), "%s/%s", MQTT_TOPIC_PREFIX, sub_topic);
    return mqtt_client.publish(topic, payload, retain);
}

/**
 * @brief Connect to the MQTT broker with a Last Will so Node-RED sees us go offline.
 */
static void connect_to_mqtt(void) {
    uint8_t mac[6];
    WiFi.macAddress(mac);

    char client_id[24];
    snprintf(client_id, sizeof(client_id), "iboost2mqtt-%02x%02x%02x", mac[3], mac[4], mac[5]);

    char will_topic[48];
    snprintf(will_topic, sizeof(will_topic), "%s/availability", MQTT_TOPIC_PREFIX);

    const char *user = (strlen(MQTT_USER) > 0) ? MQTT_USER : NULL;
    const char *pass = (strlen(MQTT_USER_PASSWORD) > 0) ? MQTT_USER_PASSWORD : NULL;

    LOGI("Connecting to MQTT as client ID %s", client_id);

    xSemaphoreTake(mqtt_semaphore, portMAX_DELAY);
    bool ok = mqtt_client.connect(client_id, user, pass, will_topic, 1, true, "offline");
    if (ok) {
        pub("availability", "online", true);

        String ip = WiFi.localIP().toString();
        char info[160];
        snprintf(info, sizeof(info),
                 "{\"fw\":\"%s\",\"ip\":\"%s\",\"freq_hz\":%lu,\"buddy_polling\":%d}",
                 FW_VERSION, ip.c_str(), (unsigned long)RADIO_FREQ_HZ, (int)ENABLE_BUDDY_POLLING);
        pub("info", info, true);
    }
    int state = mqtt_client.state();
    xSemaphoreGive(mqtt_semaphore);

    if (ok) {
        LOGI("Connected to MQTT");
    } else {
        LOGW("MQTT connect failed, state=%d, retrying in 5 s", state);
        vTaskDelay(5000 / portTICK_PERIOD_MS);
    }
}

static void start_ota(void) {
    ArduinoOTA.setHostname(HOSTNAME);
    if (strlen(OTA_PASSWORD) > 0) {
        ArduinoOTA.setPassword(OTA_PASSWORD);
    }
    ArduinoOTA.onStart([]() { LOGI("OTA update starting"); });
    ArduinoOTA.onEnd([]() { LOGI("OTA update finished"); });
    ArduinoOTA.onError([](ota_error_t error) { LOGE("OTA error %u", (unsigned)error); });
    ArduinoOTA.begin();
    LOGI("OTA ready, hostname %s", HOSTNAME);
}

/* ------------------------------------------------------------------------ */
/* Publishing                                                                */
/* ------------------------------------------------------------------------ */

/**
 * @brief Publish what the main unit just told us. Must not be called while
 * holding g_status_mux.
 */
static void publish_reply(const ib_status_t &s, uint8_t request) {
    if (xSemaphoreTake(mqtt_semaphore, 250 / portTICK_PERIOD_MS) != pdTRUE) {
        LOGW("MQTT busy, reply not published");
        return;
    }

    if (!mqtt_client.connected()) {
        xSemaphoreGive(mqtt_semaphore);
        LOGW("MQTT not connected, reply not published");
        return;
    }

    char buf[32];

    pub("status", water_state_text(s.water));

    snprintf(buf, sizeof(buf), "%d", (int)s.heating_w);
    pub("heating_w", buf);

    snprintf(buf, sizeof(buf), "%ld", (long)s.grid_w);
    pub("grid_w", buf);

    pub("sender_battery", s.battery_known ? (s.battery_ok ? "ok" : "low") : "unknown");

    snprintf(buf, sizeof(buf), "%u", (unsigned)s.lqi);
    pub("lqi", buf);

    snprintf(buf, sizeof(buf), "%d", (int)s.rssi_dbm);
    pub("rssi_dbm", buf);

    if (request == SAVED_TODAY) {
        snprintf(buf, sizeof(buf), "%.3f", s.today_wh / 1000.0);
        pub("solar_kwh_today", buf);
    }

    if (time_valid()) {
        snprintf(buf, sizeof(buf), "%lu", (unsigned long)time(nullptr));
        pub("last_packet", buf);
    }

    // Everything in one message as well
    JsonDocument doc;
    doc["status"]        = water_state_text(s.water);
    doc["heating_w"]     = s.heating_w;
    doc["grid_w"]        = s.grid_w;
    doc["boost_min"]     = s.boost_minutes;
    doc["battery"]       = s.battery_known ? (s.battery_ok ? "ok" : "low") : "unknown";
    doc["today_kwh"]     = s.today_wh / 1000.0;
    doc["yesterday_kwh"] = s.yesterday_wh / 1000.0;
    doc["last7_kwh"]     = s.last7_wh / 1000.0;
    doc["last28_kwh"]    = s.last28_wh / 1000.0;
    doc["total_kwh"]     = s.total_wh / 1000.0;
    doc["lqi"]           = s.lqi;
    doc["rssi_dbm"]      = s.rssi_dbm;
    doc["ts"]            = time_valid() ? (uint32_t)time(nullptr) : 0;
    doc["uptime_s"]      = (uint32_t)(millis() / 1000);

    char msg[384];
    size_t n = serializeJson(doc, msg, sizeof(msg));
    if (n > 0 && n < sizeof(msg)) {
        pub("state", msg);
    } else {
        LOGW("State JSON too long (%u), not published", (unsigned)n);
    }

    xSemaphoreGive(mqtt_semaphore);
}

/* ------------------------------------------------------------------------ */
/* Radio receive                                                             */
/* ------------------------------------------------------------------------ */

#if LOG_RAW_FRAMES
static void log_frame(const byte *p, byte n, bool crc_ok, int16_t rssi, uint8_t lqi) {
    char hex[3 * 62 + 1];
    uint8_t m = (n > 61) ? 61 : n;
    for (uint8_t i = 0; i < m; i++) {
        snprintf(&hex[i * 3], 4, "%02x ", p[i]);
    }
    hex[m * 3] = '\0';
    Serial.printf("RX len=%u crc=%s rssi=%d lqi=%u : %s\n",
                  (unsigned)n, crc_ok ? "ok" : "BAD", (int)rssi, (unsigned)lqi, hex);
}
#endif

static void count_bad_frame(void) {
    portENTER_CRITICAL(&g_status_mux);
    g_status.bad_frame_count++;
    portEXIT_CRITICAL(&g_status_mux);
}

/**
 * @brief Work out what a received frame is and act on it.
 *
 * Byte 2 of a frame says who sent it:
 *   0x01  iBoost sender (grid clamp), 44 bytes
 *   0x21  iBoost Buddy request, 29 bytes
 *   0x22  iBoost main unit reply
 */
static void handle_frame(const byte *packet, byte pkt_size, bool crc_ok,
                         int16_t rssi, uint8_t lqi, uint8_t *best_lqi) {
#if LOG_RAW_FRAMES
    log_frame(packet, pkt_size, crc_ok, rssi, lqi);
#endif

    if (!crc_ok || pkt_size < 3) {
        count_bad_frame();
        return;
    }

    uint8_t type = packet[2];

    // Sender or Buddy frame: learn the address and track the link quality
    if ((type == 0x21 && pkt_size == 29) || (type == 0x01 && pkt_size == 44)) {
        bool new_address = false;

        portENTER_CRITICAL(&g_status_mux);
        g_status.sender_pkt_count++;
        g_status.lqi = lqi;
        g_status.rssi_dbm = rssi;
        if (lqi < *best_lqi) {          // stronger than anything heard so far
            *best_lqi = lqi;
            s_addr[0] = packet[0];
            s_addr[1] = packet[1];
            g_status.address_valid = true;
            new_address = true;
        }
        portEXIT_CRITICAL(&g_status_mux);

        LOGI("Sender/Buddy frame: type=0x%02x len=%u RSSI=%d LQI=%u",
                 type, (unsigned)pkt_size, (int)rssi, (unsigned)lqi);
        if (new_address) {
            LOGI("iBoost address set to %02x%02x", packet[0], packet[1]);
        }
        return;
    }

    // Main unit reply
    if (type == 0x22) {
        if (pkt_size < 29) {
            LOGW("Short main unit frame, len=%u (expected at least 29)", (unsigned)pkt_size);
            count_bad_frame();
            return;
        }

        // Only accept replies for the sender we are tracking, so a neighbour's
        // iBoost cannot mix its figures into ours.
        uint8_t a0, a1;
        bool valid;
        portENTER_CRITICAL(&g_status_mux);
        a0 = s_addr[0];
        a1 = s_addr[1];
        valid = g_status.address_valid;
        portEXIT_CRITICAL(&g_status_mux);

        if (!valid) {
            LOGD("Main unit frame ignored: no sender heard yet");
            return;
        }
        if (packet[0] != a0 || packet[1] != a1) {
            LOGW("Main unit frame for %02x%02x ignored (ours is %02x%02x)",
                     packet[0], packet[1], a0, a1);
            return;
        }

        // Copy the values out. Direct casts of an unaligned buffer can crash the ESP32.
        int16_t heating;
        int32_t p1, p2;
        memcpy(&heating, &packet[16], sizeof(heating));
        memcpy(&p1, &packet[18], sizeof(p1));
        memcpy(&p2, &packet[25], sizeof(p2));

        uint8_t request   = packet[24];         // which request this answers
        uint8_t boost     = packet[5];          // boost time remaining (minutes)
        bool by_solar     = (packet[6] == 0);
        bool tank_hot     = (packet[7] == 1);
        bool battery_ok   = (packet[12] == 0);
        int32_t grid_w    = p1 / MAGIC_NUMBER;  // negative = exporting

        water_state_t ws;
        if (tank_hot)           ws = WT_HOT;
        else if (boost > 0)     ws = WT_BOOST;
        else if (by_solar)      ws = WT_HEATING;
        else                    ws = WT_OFF;

        portENTER_CRITICAL(&g_status_mux);
        g_status.reply_count++;
        g_status.last_reply_ms = millis();
        g_status.lqi = lqi;
        g_status.rssi_dbm = rssi;
        g_status.water = ws;
        g_status.heating_w = heating;
        g_status.grid_w = grid_w;
        g_status.boost_minutes = boost;
        g_status.battery_known = true;
        g_status.battery_ok = battery_ok;
        switch (request) {
            case SAVED_TODAY:      g_status.today_wh = p2;     break;
            case SAVED_YESTERDAY:  g_status.yesterday_wh = p2; break;
            case SAVED_LAST_7:     g_status.last7_wh = p2;     break;
            case SAVED_LAST_28:    g_status.last28_wh = p2;    break;
            case SAVED_TOTAL:      g_status.total_wh = p2;     break;
            default: break;
        }
        portEXIT_CRITICAL(&g_status_mux);

        LOGI("iBoost reply (req 0x%02x): %s, heating %d W, grid %ld W, battery %s, LQI %u, RSSI %d",
                 request, water_state_text(ws), (int)heating, (long)grid_w,
                 battery_ok ? "ok" : "LOW", (unsigned)lqi, (int)rssi);

        ib_status_t snap;
        status_get(&snap);
        publish_reply(snap, request);
        return;
    }

    LOGD("Ignored frame: type=0x%02x len=%u", type, (unsigned)pkt_size);
}

/**
 * @brief Poll the CC1101 for received frames.
 */
static void receive_packet_task(void *parameter) {
    byte packet[65];            // The CC1101 library sets the biggest packet at 61
    uint8_t best_lqi = 255;     // best (lowest) LQI seen from the sender so far

    for (;;) {
        if (xSemaphoreTake(radio_semaphore, 250 / portTICK_PERIOD_MS) == pdTRUE) {
            memset(packet, 0, sizeof(packet));
            byte pkt_size = radio.getPacket(packet);

            bool crc_ok = false;
            int16_t rssi = 0;
            uint8_t lqi = 0;
            if (pkt_size > 0) {
                crc_ok = radio.crcok();
                rssi = radio.getRSSIdbm();
                lqi = radio.getLQI();
            }
            xSemaphoreGive(radio_semaphore);        // radio free again, decode and publish below

            if (pkt_size > 0) {
                handle_frame(packet, pkt_size, crc_ok, rssi, lqi, &best_lqi);
            }
        } else {
            LOGW("Unable to take radio_semaphore");
        }

        vTaskDelay(250 / portTICK_PERIOD_MS);       // Give some time so other tasks can run
    }
}

/* ------------------------------------------------------------------------ */
/* Radio transmit (Buddy polling)                                            */
/* ------------------------------------------------------------------------ */

/**
 * @brief Transmit a packet to the iBoost main unit to request information,
 * in effect a fake iBoost Buddy message. One 29 byte frame every
 * PING_IBOOST_UNIT_MS is a duty cycle of well under 0.1 percent.
 */
static void transmit_packet_task(void *parameter) {
    uint8_t tx_buffer[32];
    uint8_t request = SAVED_TODAY;

    for (;;) {
        uint8_t a0, a1;
        bool valid;
        portENTER_CRITICAL(&g_status_mux);
        a0 = s_addr[0];
        a1 = s_addr[1];
        valid = g_status.address_valid;
        portEXIT_CRITICAL(&g_status_mux);

        if (valid) {
            // whilst the radio is transmitting no other radio operation should be in progress
            xSemaphoreTake(radio_semaphore, portMAX_DELAY);

            memset(tx_buffer, 0, sizeof(tx_buffer));

            if ((request < SAVED_TODAY) || (request > SAVED_TOTAL))
                request = SAVED_TODAY;

            // Payload
            tx_buffer[0]  = a0;
            tx_buffer[1]  = a1;
            tx_buffer[2]  = 0x21;
            tx_buffer[3]  = 0x8;
            tx_buffer[4]  = 0x92;
            tx_buffer[5]  = 0x7;
            tx_buffer[8]  = 0x24;
            tx_buffer[10] = 0xa0;
            tx_buffer[11] = 0xa0;
            tx_buffer[12] = request;    // request information (on this topic) from the main unit
            tx_buffer[14] = 0xa0;
            tx_buffer[15] = 0xa0;
            tx_buffer[16] = 0xc8;

            radio.strobe(CC1101_SIDLE);
            radio.writeRegister(CC1101_TXFIFO, 0x1d);                   // packet length
            radio.writeBurstRegister(CC1101_TXFIFO, tx_buffer, 29);     // write the data to the TX FIFO
            radio.strobe(CC1101_STX);
            delay(5);
            radio.strobe(CC1101_SWOR);
            delay(5);

            radio.setRXstate();

            LOGI("Sent Buddy request 0x%02x", request);

            request++;

            xSemaphoreGive(radio_semaphore);
        }

        vTaskDelay(PING_IBOOST_UNIT_MS / portTICK_PERIOD_MS);
    }
}

/* ------------------------------------------------------------------------ */
/* Radio setup                                                               */
/* ------------------------------------------------------------------------ */

/**
 * @brief Set up the CC1101 for receiving iBoost packets.
 */
/**
 * @brief Checks that a CC1101 answers on the SPI bus before the radio is configured.
 *        A missing or miswired radio must not stop WiFi, MQTT and the display.
 */
static bool radio_probe(void) {
    pinMode(SS_PIN, OUTPUT);        // not MISO: its pinMode is set before SPI.begin()
    digitalWrite(SS_PIN, HIGH);
    cc1101_miso_timeout = false;
    radio.reset();
    delay(5);                       // let the chip finish its reset
    byte part = radio.readStatusRegister(CC1101_PARTNUM);
    byte ver  = radio.readStatusRegister(CC1101_VERSION);
    LOGI("CC1101 probe: part 0x%02X, version 0x%02X%s", part, ver,
         cc1101_miso_timeout ? " (MISO never went low)" : "");
    bool ok = !cc1101_miso_timeout && ver != 0x00 && ver != 0xFF;
    if (!ok) {
        LOGE("CC1101 is not answering. Check VCC on 3V3, GND, CSN to GPIO 5, SCLK to 18, MISO to 19, MOSI to 23 and the soldered joints.");
        LOGE("Radio disabled for now. WiFi, MQTT and the display carry on.");
#if RADIO_PIN_TEST_ON_FAIL
        radio_pin_test();
#endif
    }
    return ok;
}

/* ---- Radio pin test (only runs when the CC1101 does not answer) ---------- */

// Waits up to 50 ms for the CC1101 to pull MISO low. Returns true if it did.
static bool bb_wait_miso_low(int miso) {
    uint32_t t0 = millis();
    while (digitalRead(miso)) {
        if (millis() - t0 > 50) return false;
    }
    return true;
}

// Bit-banged SPI byte, mode 0, most significant bit first.
static uint8_t bb_xfer(int sck, int mosi, int miso, uint8_t out) {
    uint8_t in = 0;
    for (int i = 7; i >= 0; i--) {
        digitalWrite(mosi, (out >> i) & 1);
        delayMicroseconds(3);
        digitalWrite(sck, HIGH);
        delayMicroseconds(3);
        in = (uint8_t)((in << 1) | (digitalRead(miso) ? 1 : 0));
        digitalWrite(sck, LOW);
        delayMicroseconds(3);
    }
    return in;
}

// Resets a CC1101 on the given four GPIOs and reads its part number and version.
// Returns false if MISO never went low (nothing answered).
static bool bb_read_ids(int csn, int sck, int mosi, int miso, uint8_t *part, uint8_t *ver) {
    pinMode(csn, OUTPUT);
    pinMode(sck, OUTPUT);
    pinMode(mosi, OUTPUT);
    pinMode(miso, INPUT_PULLUP);
    digitalWrite(sck, LOW);
    digitalWrite(mosi, LOW);
    digitalWrite(csn, HIGH);
    delay(2);
    digitalWrite(csn, LOW);
    if (!bb_wait_miso_low(miso)) { digitalWrite(csn, HIGH); return false; }
    bb_xfer(sck, mosi, miso, 0x30);                 // SRES, reset the chip
    bb_wait_miso_low(miso);
    digitalWrite(csn, HIGH);
    delay(5);

    digitalWrite(csn, LOW);
    if (!bb_wait_miso_low(miso)) { digitalWrite(csn, HIGH); return false; }
    bb_xfer(sck, mosi, miso, 0x30 | 0xC0);          // read status register PARTNUM
    *part = bb_xfer(sck, mosi, miso, 0x00);
    digitalWrite(csn, HIGH);
    delayMicroseconds(20);

    digitalWrite(csn, LOW);
    if (!bb_wait_miso_low(miso)) { digitalWrite(csn, HIGH); return false; }
    bb_xfer(sck, mosi, miso, 0x31 | 0xC0);          // read status register VERSION
    *ver = bb_xfer(sck, mosi, miso, 0x00);
    digitalWrite(csn, HIGH);
    return true;
}

/**
 * @brief Works out why the CC1101 is silent. Runs once at start-up, only when
 *        the normal probe failed. Prints a report on the serial port.
 *        1. Checks MISO against CSN with a pull-up on MISO.
 *        2. Tries every way of assigning GPIO 5, 18, 19 and 23 to CSN, SCLK,
 *           MOSI and MISO with bit-banged SPI, so a wire on the wrong pin shows up.
 */
static void radio_pin_test(void) {
    LOGI("---- CC1101 pin test start ----");
    SPI.end();     // give the SPI pins back so they can be driven by hand

    pinMode(SS_PIN, OUTPUT);
    pinMode(MISO_PIN, INPUT_PULLUP);
    digitalWrite(SS_PIN, HIGH);
    delay(10);
    int miso_hi = digitalRead(MISO_PIN);
    digitalWrite(SS_PIN, LOW);
    delay(10);
    int miso_lo = digitalRead(MISO_PIN);
    digitalWrite(SS_PIN, HIGH);
    LOGI("Test 1: MISO (GPIO %d) reads %d with CSN high and %d with CSN low. A working radio gives 1 then 0.",
         MISO_PIN, miso_hi, miso_lo);
    if (miso_hi == 1 && miso_lo == 1) {
        LOGW("MISO never goes low: the CC1101 is not pulling it down. CSN (GPIO %d) or MISO is not reaching the chip, or the chip is dead.", SS_PIN);
    } else if (miso_hi == 0 && miso_lo == 0) {
        LOGW("MISO is stuck low even with CSN high: it is shorted to GND or something else is driving it.");
    } else if (miso_hi == 1 && miso_lo == 0) {
        LOGI("CSN and MISO both reach a powered chip. If test 2 fails, suspect MOSI or SCLK.");
    }

    const int pins[4] = {5, 18, 19, 23};
    const char *names[4] = {"CSN", "SCLK", "MOSI", "MISO"};
    bool found = false;
    int tried = 0;
    // pins[a] drives CSN, pins[b] SCLK, pins[c] MOSI, pins[d] MISO
    for (int a = 0; a < 4; a++) for (int b = 0; b < 4; b++) for (int c = 0; c < 4; c++) for (int d = 0; d < 4; d++) {
        if (a == b || a == c || a == d || b == c || b == d || c == d) continue;
        uint8_t part = 0, ver = 0;
        tried++;
        bool answered = bb_read_ids(pins[a], pins[b], pins[c], pins[d], &part, &ver);
        if (answered && ver != 0x00 && ver != 0xFF) {
            found = true;
            LOGI("Test 2: radio ANSWERS with CSN=GPIO %d, SCLK=GPIO %d, MOSI=GPIO %d, MISO=GPIO %d (part 0x%02X, version 0x%02X)",
                 pins[a], pins[b], pins[c], pins[d], part, ver);
            bool as_planned = (pins[a] == 5 && pins[b] == 18 && pins[c] == 23 && pins[d] == 19);
            if (as_planned) {
                LOGI("That is the planned wiring, so the wiring is fine and the problem is in how the hardware SPI is set up. Send this log to Claude.");
            } else {
                for (int k = 0; k < 4; k++) pinMode(pins[k], INPUT);
                LOGW("That is NOT the planned wiring (planned: CSN 5, SCLK 18, MOSI 23, MISO 19). Move the wires, or tell Claude and the firmware pins can be changed.");
            }
        }
    }
    if (!found) {
        LOGW("Test 2: no CC1101 answered in any of the %d ways of assigning GPIO 5, 18, 19 and 23 to CSN, SCLK, MOSI and MISO.", tried);
        LOGW("So the module is not reachable on these four pins. Suspect the module itself (a failed or fake chip), a wire on a different GPIO, or its pin labels.");
    }
    (void)names;
    LOGI("---- CC1101 pin test end ----");
}

static void radio_setup(void) {
    // CC1101 frequency word = freq * 2^16 / 26 MHz crystal
    const uint32_t freq_word = (uint32_t)((((uint64_t)RADIO_FREQ_HZ) << 16) / 26000000ULL);

    radio.reset();
    radio.begin(RADIO_FREQ_HZ);
    radio.setMaxPktSize(61);
    radio.writeRegister(CC1101_FREQ2, (freq_word >> 16) & 0xFF);
    radio.writeRegister(CC1101_FREQ1, (freq_word >> 8) & 0xFF);
    radio.writeRegister(CC1101_FREQ0, freq_word & 0xFF);
    radio.writeRegister(CC1101_FSCTRL1, 0x08); // fif=203.125kHz
    radio.writeRegister(CC1101_FSCTRL0, 0x00); // No offset
    radio.writeRegister(CC1101_MDMCFG4, 0x5B); // CHANBW_E = 1 CHANBW_M=1 BWchannel =325kHz   DRATE_E=11
    radio.writeRegister(CC1101_MDMCFG3, 0xF8); // DRATE_M=248 RDATA=99.975kBaud
    radio.writeRegister(CC1101_MDMCFG2, 0x03); // Disable digital DC blocking filter before demodulator enabled. MOD_FORMAT=000 (2-FSK) Manchester Coding disabled Combined sync-word qualifier mode = 30/32 sync word bits detected
    radio.writeRegister(CC1101_MDMCFG1, 0x22); // Forward error correction disabled 4 preamble bytes transmitted CHANSPC_E=2
    radio.writeRegister(CC1101_MDMCFG0, 0xF8); // CHANSPC_M=248 200kHz channel spacing
    radio.writeRegister(CC1101_CHANNR, 0x00); // The 8-bit unsigned channel number, which is multiplied by the channel spacing setting and added to the base frequency.
    radio.writeRegister(CC1101_DEVIATN, 0x47); // DEVIATION_E=4 DEVIATION_M=7 ±47.607 kHz deviation
    radio.writeRegister(CC1101_FREND1, 0xB6); // Adjusts RX RF device
    radio.writeRegister(CC1101_FREND0, 0x10); // Adjusts TX RF device
    radio.writeRegister(CC1101_MCSM0, 0x18); // Calibrates whngoing from IDLE to RX or TX (or FSTXON) PO_TIMEOUT 149-155uS Pin control disabled XOSC off in sleep mode
    //radio.writeRegister(CC1101_MCSM1, 0x00); // Channel clear = always Return to idle after packet reception Return to idle after transmission
    radio.writeRegister(CC1101_FOCCFG, 0x1D); // The frequency compensation loop gain to be used before a sync word is detected = 4K The frequency compensation loop gain to be used after a sync word is Detected = K/2 The saturation point for the frequency offset compensation algorithm = ±BWchannel /8
    radio.writeRegister(CC1101_BSCFG, 0x1C); // The clock recovery feedback loop integral gain to be used before a sync word is detected = KI The clock recovery feedback loop proportional gain to be used before a sync word is detected = 2KP The clock recovery feedback loop integral gain to be used after a sync word is Detected = KI/2 The clock recovery feedback loop proportional gain to be used after a sync word is detected = KP The saturation point for the data rate offset compensation algorithm = ±0 (No data rate offset compensation performed)
    radio.writeRegister(CC1101_AGCCTRL2, 0xC7); // The 3 highest DVGA gain settings can not be used. Maximum allowable LNA + LNA 2 gain relative to the maximum possible gain. Target value for the averaged amplitude from the digital channel filter = 42dB
    radio.writeRegister(CC1101_AGCCTRL1, 0x00); // LNA 2 gain is decreased to minimum before decreasing LNA gain Relative carrier sense threshold disabled Sets the absolute RSSI threshold for asserting carrier sense to MAGN_TARGET
    radio.writeRegister(CC1101_AGCCTRL0, 0xB2); // Sets the level of hysteresis on the magnitude deviation (internal AGC signal that determine gain changes) to Medium hysteresis, medium asymmetric dead zone, medium gain Sets the number of channel filter samples from a gain adjustment has been made until the AGC algorithm starts accumulating new samples to 32 samples AGC gain never frozen
    radio.writeRegister(CC1101_FSCAL3, 0xEA); // Detailed calibration
    radio.writeRegister(CC1101_FSCAL2, 0x2A); //
    radio.writeRegister(CC1101_FSCAL1, 0x00); //
    radio.writeRegister(CC1101_FSCAL0, 0x1F); //
    radio.writeRegister(CC1101_FSTEST, 0x59); // Test register
    radio.writeRegister(CC1101_TEST2, 0x81); // Values to be used from SmartRF software
    radio.writeRegister(CC1101_TEST1, 0x35); //
    radio.writeRegister(CC1101_TEST0, 0x09); //
    radio.writeRegister(CC1101_IOCFG2, 0x0B); // Active High Serial Clock
    radio.writeRegister(CC1101_IOCFG0, 0x46); // Analog temperature sensor disabled Active High Asserts when sync word has been sent / received, and de-asserts at the end of the packet
    radio.writeRegister(CC1101_PKTCTRL1, 0x04); // Sync word is always accepted Automatic flush of RX FIFO when CRC is not OK disabled Two status bytes will be appended to the payload of the packet. The status bytes contain RSSI and LQI values, as well as CRC OK. No address checkof received packages.
    radio.writeRegister(CC1101_PKTCTRL0, 0x05); // Data whitening off Normal mode, use FIFOs for RX and TX CRC calculation in TX and CRC check in RX enabled Variable packet length mode. Packet length configured by the first byte after sync word
    radio.writeRegister(CC1101_ADDR, 0x00); // Address used for packet filtration. Optional broadcast addresses are 0 (0x00) and 255 (0xFF).

    static uint8_t paTable[] = {0xC6, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F};
    radio.writeBurstRegister(CC1101_PATABLE, paTable, sizeof(paTable));

    radio.strobe(CC1101_SIDLE);
    radio.strobe(CC1101_SPWD);

    radio.setIDLEstate();                 // set to receive once setup of the program is finished

    LOGI("CC1101 set up at %lu Hz (frequency word 0x%06lX), radio idle",
             (unsigned long)RADIO_FREQ_HZ, (unsigned long)freq_word);
}
