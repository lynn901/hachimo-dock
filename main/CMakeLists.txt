idf_component_register(SRCS "main.c"
    PRIV_REQUIRES app_audio_rec app_config app_connectivity app_display app_dock_ui app_hardware app_rpc app_tof app_vision
        esp_iris esp_mosaico_app_recovery esp_mosaico_gsp_bundle esp_mosaico_gsp_iris
        freertos esp_timer mbedtls nvs_flash log)
