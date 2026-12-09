idf_component_register(
    SRCS "src/w5500_core.c"
         "src/w5500_proto.c"
         "src/w5500_socket.c"
         "src/w5500_net.c"
         "src/w5500_tls.c"
         "src/w5500_netif.c"
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "src"
    REQUIRES esp_driver_spi esp_eth esp_netif
    PRIV_REQUIRES esp_driver_gpio esp_timer esp_hw_support esp_rom esp_event mbedtls log freertos
)

# Stricter warnings for this component's own sources only
target_compile_options(${COMPONENT_LIB} PRIVATE -Wextra -Wno-unused-parameter -Wshadow)
