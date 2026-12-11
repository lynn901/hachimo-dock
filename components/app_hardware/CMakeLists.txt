idf_component_register(SRCS "app_hardware.c"
    INCLUDE_DIRS "include"
    REQUIRES esp-mosaico-bsp mosaico_module_interact
    PRIV_REQUIRES espressif__button log esp_timer)
