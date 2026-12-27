idf_component_register(SRCS "app_main.c" "clips.c" "sx1262.c" "wifi_radio.c" "ble_radio.c"
                       INCLUDE_DIRS "."
                       REQUIRES esp_sdr sdr_os board_xtal esp_timer nvs_flash esp_wifi esp_netif esp_event bt)
