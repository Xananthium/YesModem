idf_component_register(SRCS "app_main.c" "sx1262.c"
                       INCLUDE_DIRS "."
                       REQUIRES airframe esp_sdr sdr_os esp_timer board_xtal nvs_flash esp_driver_gpio esp_driver_spi bt)
