idf_component_register(SRCS "mms-code.c" "network_log.c"
                    INCLUDE_DIRS "."
                    PRIV_REQUIRES esp_driver_gpio esp_driver_i2c esp_timer
                                  esp_wifi esp_event esp_netif nvs_flash lwip)
