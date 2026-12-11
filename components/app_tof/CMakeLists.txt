idf_component_register(SRCS "app_tof.c"
    INCLUDE_DIRS "include"
    REQUIRES mosaico_module_tof mosaico_module_mgr esp-mosaico-bsp
    PRIV_REQUIRES esp_driver_gpio esp_driver_i2c freertos log)
