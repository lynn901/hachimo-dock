idf_component_register(SRCS "app_connectivity.c"
    INCLUDE_DIRS "include"
    REQUIRES app_config esp_wifi esp_netif esp_event bt nvs_flash log freertos)
