idf_component_register(SRCS "main.c"
                       INCLUDE_DIRS "."
                       REQUIRES w5500_native esp_netif esp_event esp_eth esp_wifi esp_http_server esp_timer nvs_flash log freertos)
