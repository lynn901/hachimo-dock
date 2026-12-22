idf_component_register(SRCS "app_rpc.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_iris app_dock_ui
    PRIV_REQUIRES freertos log esp_http_server)
