idf_component_register(SRCS "test_app_main.c" "test_chip.c" "test_net.c"
                       INCLUDE_DIRS "."
                       REQUIRES unity w5500_native esp_driver_gpio esp_timer log freertos
                       WHOLE_ARCHIVE)
