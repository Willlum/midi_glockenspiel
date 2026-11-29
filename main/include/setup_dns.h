#pragma once

#include "esp_err.h"
#include "esp_netif.h"

esp_err_t setup_dns_start(esp_netif_t *ap_netif);
void setup_dns_stop(void);
