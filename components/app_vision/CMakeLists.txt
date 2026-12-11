idf_component_register(SRCS "app_vision.cpp"
    INCLUDE_DIRS "include"
    REQUIRES mosaico_module_camera esp_driver_ppa esp_mm
    PRIV_REQUIRES espressif__human_face_detect espressif__esp-dl espressif__esp_video espressif__esp_cam_sensor esp_driver_gpio log)
