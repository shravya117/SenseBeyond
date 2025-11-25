/*
  Sender app_main.c for SenseBeyond (AP+STA / STA raw TX) — tuned for OOM robustness
  - Uses STA interface for esp_wifi_80211_tx
  - Appends a small 8-byte payload to avoid header-only frames being rejected
  - Enforces a minimum TX interval (200 ms) to avoid OOMs
  - Keeps event-driven logic and exponential-ish backoff on ESP_ERR_NO_MEM
  - Does NOT call esp_wifi_set_channel() before esp_wifi_start()
*/

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#define TAG "CSI_SENDER"

/* Event bits */
static EventGroupHandle_t sender_events;
static const int BIT_STA_CONNECTED = BIT0;
static const int BIT_WIFI_STARTED  = BIT1;

static uint8_t target_mac[6] = {0};

/* Helper: parse MAC string "aa:bb:cc:dd:ee:ff" to 6 bytes */
static bool parse_mac(const char *text, uint8_t mac[6]) {
    if (!text) return false;
    int values[6] = {0};
    if (sscanf(text, "%x:%x:%x:%x:%x:%x",
               &values[0], &values[1], &values[2],
               &values[3], &values[4], &values[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; ++i) mac[i] = (uint8_t)values[i];
    return true;
}

/* Wi-Fi event handler - handles AP start, station assoc/disassoc */
static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data) {
    (void)arg;
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_START) {
        ESP_LOGI(TAG, "WIFI_EVENT_AP_START received");
        xEventGroupSetBits(sender_events, BIT_WIFI_STARTED);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *event = (wifi_event_ap_staconnected_t *)event_data;
        ESP_LOGI(TAG, "Station joined: %02x:%02x:%02x:%02x:%02x:%02x AID %d",
                 event->mac[0], event->mac[1], event->mac[2],
                 event->mac[3], event->mac[4], event->mac[5], event->aid);
        xEventGroupSetBits(sender_events, BIT_STA_CONNECTED);
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *event = (wifi_event_ap_stadisconnected_t *)event_data;
        ESP_LOGW(TAG, "Station left: %02x:%02x:%02x:%02x:%02x:%02x AID %d",
                 event->mac[0], event->mac[1], event->mac[2],
                 event->mac[3], event->mac[4], event->mac[5], event->aid);
        xEventGroupClearBits(sender_events, BIT_STA_CONNECTED);
    } else {
        /* ignore other events */
    }
}

/* Initialize SoftAP+STA and start Wi-Fi in APSTA mode. */
static void init_apsta(void) {
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    /* Register event handler for Wi-Fi events */
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                    ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL));

    /* Configure AP */
    wifi_config_t wifi_ap_config = {0};
    strlcpy((char *)wifi_ap_config.ap.ssid, CONFIG_SENSEBEYOND_SENDER_SSID, sizeof(wifi_ap_config.ap.ssid));
    wifi_ap_config.ap.ssid_len = (uint8_t)strlen(CONFIG_SENSEBEYOND_SENDER_SSID);
    wifi_ap_config.ap.channel = CONFIG_SENSEBEYOND_SENDER_CHANNEL;
    wifi_ap_config.ap.max_connection = 2;
    wifi_ap_config.ap.beacon_interval = 100;

    size_t pass_len = strlen(CONFIG_SENSEBEYOND_SENDER_PASSWORD);
    if (pass_len > 0) {
        strlcpy((char *)wifi_ap_config.ap.password, CONFIG_SENSEBEYOND_SENDER_PASSWORD, sizeof(wifi_ap_config.ap.password));
        wifi_ap_config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        wifi_ap_config.ap.authmode = WIFI_AUTH_OPEN;
    }

    /* Set AP+STA mode */
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_ap_config));

    /* Do not call esp_wifi_set_channel() here before esp_wifi_start() */
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "APSTA start requested: SSID '%s' channel %d",
             CONFIG_SENSEBEYOND_SENDER_SSID, (int)wifi_ap_config.ap.channel);
}

/* traffic_inject_task - tuned for fewer OOMs (small payload + min delay) */
static void traffic_inject_task(void *arg) {
    (void)arg;

    /* Wait for Wi-Fi to start (BIT_WIFI_STARTED), or timeout after 10s */
    EventBits_t bits = xEventGroupWaitBits(sender_events, BIT_WIFI_STARTED, pdFALSE, pdFALSE, pdMS_TO_TICKS(10000));
    if ((bits & BIT_WIFI_STARTED) == 0) {
        ESP_LOGW(TAG, "Wi-Fi did not report start within 10s; proceeding anyway (tx may fail)");
    } else {
        ESP_LOGI(TAG, "Wi-Fi started event seen");
    }

    /* Validate target_mac */
    bool target_is_zero = true;
    for (int i = 0; i < 6; ++i) if (target_mac[i] != 0) { target_is_zero = false; break; }
    if (target_is_zero) {
        ESP_LOGW(TAG, "Target MAC is all zeros - check CONFIG_SENSEBEYOND_TARGET_MAC");
    } else {
        ESP_LOGI(TAG, "Target MAC: %02x:%02x:%02x:%02x:%02x:%02x",
                 target_mac[0], target_mac[1], target_mac[2], target_mac[3], target_mac[4], target_mac[5]);
    }

    /* Use smaller payload: 8 bytes */
    #define TX_PAYLOAD_LEN 8

    struct __attribute__((packed)) {
        uint8_t frame_ctrl[2];
        uint8_t duration[2];
        uint8_t addr1[6];
        uint8_t addr2[6];
        uint8_t addr3[6];
        uint16_t seq_ctrl;
        uint8_t payload[TX_PAYLOAD_LEN];
    } tx_frame;

    /* initialize header and payload */
    tx_frame.frame_ctrl[0] = 0x48; /* Data frame with ToDS bit as before */
    tx_frame.frame_ctrl[1] = 0x01;
    tx_frame.duration[0] = 0x00;
    tx_frame.duration[1] = 0x00;
    tx_frame.seq_ctrl = 0;
    for (size_t i = 0; i < TX_PAYLOAD_LEN; ++i) tx_frame.payload[i] = (uint8_t)(i & 0xFF);

    uint16_t sequence = 0;

    /* Enforce minimum delay of 200 ms to reduce TX queue pressure */
    const TickType_t min_delay = pdMS_TO_TICKS(500);
    TickType_t base_delay_cfg = pdMS_TO_TICKS(CONFIG_SENSEBEYOND_TX_INTERVAL_MS);
    const TickType_t base_delay = (base_delay_cfg < min_delay) ? min_delay : base_delay_cfg;
    const TickType_t max_delay = base_delay * 10U;
    TickType_t current_delay = base_delay;

    uint32_t throttled_errors = 0;

    /* Fetch STA MAC (we'll use this as our "source" MAC in addr2/addr3) */
    uint8_t sta_mac[6] = {0};
    if (esp_wifi_get_mac(WIFI_IF_STA, sta_mac) == ESP_OK) {
        ESP_LOGI(TAG, "Initial STA MAC: %02x:%02x:%02x:%02x:%02x:%02x",
                 sta_mac[0], sta_mac[1], sta_mac[2], sta_mac[3], sta_mac[4], sta_mac[5]);
    } else {
        ESP_LOGW(TAG, "Could not get STA MAC at startup; will retry on tx");
        memset(sta_mac, 0, sizeof(sta_mac));
    }

    while (true) {
        /* Wait for a station to connect to our AP (blocks indefinitely) */
        xEventGroupWaitBits(sender_events, BIT_STA_CONNECTED, pdFALSE, pdFALSE, portMAX_DELAY);

        /* Ensure STA MAC is valid; fetch if zero */
        bool sta_zero = true;
        for (int i = 0; i < 6; ++i) if (sta_mac[i] != 0) { sta_zero = false; break; }
        if (sta_zero) {
            if (esp_wifi_get_mac(WIFI_IF_STA, sta_mac) == ESP_OK) {
                ESP_LOGI(TAG, "Fetched STA MAC before tx: %02x:%02x:%02x:%02x:%02x:%02x",
                         sta_mac[0], sta_mac[1], sta_mac[2], sta_mac[3], sta_mac[4], sta_mac[5]);
            } else {
                ESP_LOGW(TAG, "Unable to fetch STA MAC before tx; skipping this tx round");
                vTaskDelay(current_delay);
                continue;
            }
        }

        /* Compose addresses: addr1 = target (receiver STA), addr2 = our STA MAC, addr3 = our STA MAC */
        memcpy(tx_frame.addr1, target_mac, sizeof(tx_frame.addr1));
        memcpy(tx_frame.addr2, sta_mac, sizeof(tx_frame.addr2));
        memcpy(tx_frame.addr3, sta_mac, sizeof(tx_frame.addr3));

        tx_frame.seq_ctrl = (uint16_t)((sequence << 4) & 0xFFF0);

        /* Buffer and length: header (24) + payload (TX_PAYLOAD_LEN) */
        const void *buf = &tx_frame;
        size_t len = 24 + TX_PAYLOAD_LEN;

        /* Sanity checks */
        if (buf == NULL || len == 0 || len > 2048) {
            ESP_LOGE(TAG, "Invalid TX buffer/length (len=%zu). Skipping.", len);
            vTaskDelay(current_delay);
            continue;
        }

        /* Use STA interface for raw tx */
        esp_err_t err = esp_wifi_80211_tx(WIFI_IF_STA, buf, len, false);
        if (err != ESP_OK) {
            if (err == ESP_ERR_NO_MEM) {
                /* backoff: increase delay (but cap at max_delay) */
                throttled_errors++;
                if ((throttled_errors % 5U) == 1U) {
                    ESP_LOGW(TAG,
                             "esp_wifi_80211_tx backoff after %" PRIu32 " OOM errors (delay=%" PRIu32 " ms)",
                             throttled_errors,
                             (uint32_t)(current_delay * portTICK_PERIOD_MS));
                }
                /* gentler increase to avoid sudden long sleeps during testing */
                TickType_t new_delay = current_delay + base_delay;
                if (new_delay > max_delay) new_delay = max_delay;
                current_delay = new_delay;
            } else {
                ESP_LOGE(TAG, "esp_wifi_80211_tx failed: %s (len=%zu)", esp_err_to_name(err), len);
            }
        } else {
            /* success: reset throttling */
            throttled_errors = 0;
            current_delay = base_delay;
            ESP_LOGD(TAG, "frame tx ok len=%zu seq=%u", len, sequence);
        }

        sequence = (sequence + 1) & 0x0FFF;
        vTaskDelay(current_delay);
    }
}

/* Main: NVS init, netif, event loop, create default AP+STA netifs, and start AP+STA */
void app_main(void) {
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    } else {
        ESP_ERROR_CHECK(ret);
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* Create both AP and STA default netifs so set_mode(APSTA) works correctly */
    esp_netif_create_default_wifi_ap();
    esp_netif_create_default_wifi_sta();

    /* Parse configured target MAC (build-time config) */
    if (!parse_mac(CONFIG_SENSEBEYOND_TARGET_MAC, target_mac)) {
        ESP_LOGE(TAG, "Invalid target MAC '%s' (check CONFIG_SENSEBEYOND_TARGET_MAC)", CONFIG_SENSEBEYOND_TARGET_MAC);
        abort();
    }

    /* Create event group used by the tx task */
    sender_events = xEventGroupCreate();
    if (sender_events == NULL) {
        ESP_LOGE(TAG, "Failed to create sender event group");
        abort();
    }

    /* Initialize and start SoftAP+STA */
    init_apsta();

    /* Create the traffic injector task pinned to any core */
    BaseType_t ok = xTaskCreatePinnedToCore(traffic_inject_task, "traffic_inject", 4096, NULL, 5, NULL, tskNO_AFFINITY);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "Failed to create traffic_inject_task");
        abort();
    }

    ESP_LOGI(TAG, "Sender app_main complete; traffic_inject_task started");
}
