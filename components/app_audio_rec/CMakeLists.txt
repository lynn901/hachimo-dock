idf_component_register(
    SRCS "app_audio_rec.c"
    INCLUDE_DIRS "include"
    REQUIRES esp-mosaico-bsp esp_codec_dev freertos log
)
