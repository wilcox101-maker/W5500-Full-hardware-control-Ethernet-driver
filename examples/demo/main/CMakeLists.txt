idf_component_register(SRCS "main.c"
                       INCLUDE_DIRS "."
                       REQUIRES w5500_native esp_netif esp_event esp_http_client mbedtls log freertos)
