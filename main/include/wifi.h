#pragma once

#include "esp_err.h"

esp_err_t wifi_connect(const char *ssid, const char *password);
esp_err_t wifi_sta_do_connect(bool wait);
esp_err_t wifi_sta_do_disconnect(void);
void wifi_disconnect(void);
