#include <string.h>
#include "protocol_examples_common.h"
#include "esp_log.h"
#include "esp_wifi.h"

#include "wifi.h"

static const char *TAG = "wifi";
static esp_netif_t *s_sta_netif = NULL;
static SemaphoreHandle_t s_semph_get_ip_addrs = NULL;

bool is_our_netif(const char *prefix, esp_netif_t *netif) {
	return strncmp(prefix, esp_netif_get_desc(netif), strlen(prefix) - 1) == 0;
}

static void handler_on_wifi_disconnect(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data) {
	wifi_event_sta_disconnected_t *disconn = event_data;
	if (disconn->reason == WIFI_REASON_ROAMING) {
		ESP_LOGD(TAG, "station roaming, do nothing");
		return;
	}
	ESP_LOGI(TAG, "Wi-Fi disconnected %d, trying to reconnect...", disconn->reason);
	esp_err_t err = esp_wifi_connect();
	if (err == ESP_ERR_WIFI_NOT_STARTED) {
		return;
	}
	ESP_ERROR_CHECK(err);
}

static void handler_on_sta_got_ip(void *arg, esp_event_base_t event_base,
                      int32_t event_id, void *event_data) {
	ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
	if (!is_our_netif(EXAMPLE_NETIF_DESC_STA, event->esp_netif)) {
		return;
	}
	ESP_LOGI(TAG, "Got IPv4 event: Interface \"%s\" address: " IPSTR, esp_netif_get_desc(event->esp_netif), IP2STR(&event->ip_info.ip));
	if (s_semph_get_ip_addrs) {
		xSemaphoreGive(s_semph_get_ip_addrs);
	} else {
		ESP_LOGI(TAG, "- IPv4 address: " IPSTR ",", IP2STR(&event->ip_info.ip));
	}
}

void wifi_start(void) {
	wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
	ESP_ERROR_CHECK(esp_wifi_init(&cfg));

	esp_netif_inherent_config_t esp_netif_config = ESP_NETIF_INHERENT_DEFAULT_WIFI_STA();
	esp_netif_config.if_desc = EXAMPLE_NETIF_DESC_STA;
	esp_netif_config.route_prio = 128;
	s_sta_netif = esp_netif_create_wifi(WIFI_IF_STA, &esp_netif_config);
	esp_wifi_set_default_wifi_sta_handlers();

	ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_FLASH));
	ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
	ESP_ERROR_CHECK(esp_wifi_start());
}


void wifi_stop(void)
{
	esp_err_t err = esp_wifi_stop();
	if (err == ESP_ERR_WIFI_NOT_INIT) {
	    return;
	}
	ESP_ERROR_CHECK(err);
	ESP_ERROR_CHECK(esp_wifi_deinit());
	ESP_ERROR_CHECK(esp_wifi_clear_default_wifi_driver_and_handlers(s_sta_netif));
	esp_netif_destroy(s_sta_netif);
	s_sta_netif = NULL;
}


esp_err_t wifi_sta_do_connect(bool wait) {
	if (wait) {
		s_semph_get_ip_addrs = xSemaphoreCreateBinary();
		if (s_semph_get_ip_addrs == NULL) {
			return ESP_ERR_NO_MEM;
		}
	}
	ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &handler_on_wifi_disconnect, NULL));
	ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &handler_on_sta_got_ip, NULL));

	esp_err_t ret = esp_wifi_connect();
	if (ret != ESP_OK) {
		ESP_LOGE(TAG, "WiFi connect failed! ret:%x", ret);
		return ret;
	}
	if (wait) {
		ESP_LOGI(TAG, "Waiting for IP(s)");
		xSemaphoreTake(s_semph_get_ip_addrs, portMAX_DELAY);
		vSemaphoreDelete(s_semph_get_ip_addrs);
		s_semph_get_ip_addrs = NULL;
	}
	return ESP_OK;
}

esp_err_t wifi_sta_do_disconnect(void) {
	ESP_ERROR_CHECK(esp_event_handler_unregister(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &handler_on_wifi_disconnect));
	ESP_ERROR_CHECK(esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &handler_on_sta_got_ip));
	return esp_wifi_disconnect();
}

void wifi_disconnect(void) {
	wifi_sta_do_disconnect();
	wifi_stop();
}

esp_err_t wifi_connect(const char *ssid, const char *password) {
	ESP_LOGI(TAG, "Start connect.");
	wifi_start();
	return wifi_sta_do_connect(true);
}
