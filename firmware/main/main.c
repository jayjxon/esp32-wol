/**
 * WoL broker for bastion, ESP32-C3 edition.
 *
 * Joins the tailnet via MicroLink (Headscale), then listens for a
 * token-checked UDP trigger on the tunnel. A valid trigger sends a
 * Wake-on-LAN magic packet for bastion on the home LAN. The caller is
 * president/wake_bastion.py on the president VPS, which is how a browser
 * (or anything else on the tailnet) can wake bastion while it is asleep:
 * bastion itself cannot receive the request, but the ESP32 can.
 */
#include <string.h>
#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_pm.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "microlink.h"

static const char *TAG = "wol-broker";

static EventGroupHandle_t wifi_events;
#define WIFI_GOT_IP BIT0

static microlink_t *ml;
static bool udp_started;

static void send_wol(void)
{
    unsigned int octet[6];
    uint8_t mac[6];
    if (sscanf(CONFIG_WOL_BASTION_MAC, "%x:%x:%x:%x:%x:%x",
               &octet[0], &octet[1], &octet[2], &octet[3], &octet[4], &octet[5]) != 6) {
        ESP_LOGE(TAG, "bad bastion MAC in config: %s", CONFIG_WOL_BASTION_MAC);
        return;
    }
    for (int i = 0; i < 6; i++) {
        mac[i] = (uint8_t)octet[i];
    }

    /* 6x 0xFF, then the MAC repeated 16 times */
    uint8_t pkt[102];
    memset(pkt, 0xFF, 6);
    for (int i = 0; i < 16; i++) {
        memcpy(pkt + 6 + i * 6, mac, 6);
    }

    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (s < 0) {
        ESP_LOGE(TAG, "socket failed");
        return;
    }
    int on = 1;
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, &on, sizeof(on));

    const char *destinations[] = {CONFIG_WOL_BROADCAST_IP, CONFIG_WOL_BASTION_IP};
    for (size_t i = 0; i < sizeof(destinations) / sizeof(destinations[0]); i++) {
        struct sockaddr_in addr = {
            .sin_family = AF_INET,
            .sin_port = htons(9),
        };
        addr.sin_addr.s_addr = inet_addr(destinations[i]);
        if (sendto(s, pkt, sizeof(pkt), 0, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
            ESP_LOGW(TAG, "sendto %s failed", destinations[i]);
        }
    }
    close(s);
    ESP_LOGI(TAG, "magic packet sent for %s", CONFIG_WOL_BASTION_MAC);
}

static void on_udp_rx(microlink_udp_socket_t *sock, uint32_t src_ip, uint16_t src_port,
                      const uint8_t *data, size_t len, void *user_data)
{
    (void)sock;
    const char *prefix = "WAKE ";
    size_t plen = strlen(prefix);
    size_t tlen = strlen(CONFIG_WOL_TOKEN);
    if (len == plen + tlen && memcmp(data, prefix, plen) == 0 &&
        memcmp(data + plen, CONFIG_WOL_TOKEN, tlen) == 0) {
        char ip[16];
        microlink_ip_to_str(src_ip, ip);
        ESP_LOGI(TAG, "valid wake trigger from %s:%u", ip, src_port);
        send_wol();
        return;
    }
    ESP_LOGW(TAG, "rejected trigger (%u bytes)", (unsigned)len);
}

static void on_state_change(microlink_t *handle, microlink_state_t state, void *user_data)
{
    ESP_LOGI(TAG, "tailscale state=%d", (int)state);
    if (state == ML_STATE_NEEDS_LOGIN) {
        char url[320];
        if (microlink_get_auth_url(handle, url, sizeof(url)) == ESP_OK) {
            ESP_LOGW(TAG, "register this device: %s", url);
        }
        return;
    }
    if (state == ML_STATE_CONNECTED && !udp_started) {
        uint32_t ip = microlink_get_vpn_ip(handle);
        char ip_str[16];
        microlink_ip_to_str(ip, ip_str);
        ESP_LOGI(TAG, "connected, VPN IP %s, listening for triggers on UDP %d",
                 ip_str, CONFIG_WOL_TRIGGER_PORT);
        microlink_udp_socket_t *sock = microlink_udp_create(handle, CONFIG_WOL_TRIGGER_PORT);
        if (!sock) {
            ESP_LOGE(TAG, "failed to create UDP trigger socket");
            return;
        }
        microlink_udp_set_rx_callback(sock, on_udp_rx, NULL);
        udp_started = true;
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        ESP_LOGW(TAG, "WiFi disconnected, reconnecting");
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "WiFi connected, IP: " IPSTR, IP2STR(&event->ip_info.ip));
        xEventGroupSetBits(wifi_events, WIFI_GOT_IP);
    }
}

static void wifi_init(void)
{
    wifi_events = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_config = {
        .sta = {
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    strncpy((char *)wifi_config.sta.ssid, CONFIG_ML_WIFI_SSID,
            sizeof(wifi_config.sta.ssid) - 1);
    strncpy((char *)wifi_config.sta.password, CONFIG_ML_WIFI_PASSWORD,
            sizeof(wifi_config.sta.password) - 1);

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    /* Modem sleep + light sleep (below) keep idle draw near 0.1 W; the cost is
     * up to one DTIM interval of trigger latency, which a wake button never
     * notices. PS_NONE (the MicroLink examples' setting) would roughly
     * triple it. */
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
    ESP_ERROR_CHECK(esp_wifi_start());
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    esp_pm_config_t pm = {
        .max_freq_mhz = 160,
        .min_freq_mhz = 40,
        .light_sleep_enable = true,
    };
    if (esp_pm_configure(&pm) != ESP_OK) {
        ESP_LOGW(TAG, "power management unavailable (PM_ENABLE off?)");
    }

    ESP_LOGI(TAG, "wol-broker booting (free heap %lu)", (unsigned long)esp_get_free_heap_size());

    wifi_init();
    xEventGroupWaitBits(wifi_events, WIFI_GOT_IP, pdFALSE, pdTRUE, portMAX_DELAY);

    microlink_config_t config = {
        .auth_key = CONFIG_ML_TAILSCALE_AUTH_KEY,
        .device_name = CONFIG_ML_DEVICE_NAME,
        .enable_derp = true,
        .enable_stun = true,
        .enable_disco = true,
        .max_peers = 8,
        .wifi_tx_power_dbm = 13,
        /* ctrl_host/ctrl_noise_pubkey stay NULL: the build-time Kconfig values
         * (sdkconfig.defaults) are used, which point at our Headscale over TLS
         * with its pinned Noise key. */
        .streaming_map_fetch = true,
    };
    ml = microlink_init(&config);
    if (!ml) {
        ESP_LOGE(TAG, "microlink_init failed");
        return;
    }
    microlink_set_state_callback(ml, on_state_change, NULL);
    ESP_ERROR_CHECK(microlink_start(ml));

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(30000));
        ESP_LOGI(TAG, "state=%d heap=%lu peers=%d",
                 (int)microlink_get_state(ml),
                 (unsigned long)esp_get_free_heap_size(),
                 microlink_get_peer_count(ml));
    }
}
