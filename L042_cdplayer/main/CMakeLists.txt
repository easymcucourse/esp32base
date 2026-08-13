idf_component_register(
    SRCS
        "app_main.c"
        "audio_i2s.c"
        "usb_host_service.c"
    INCLUDE_DIRS "."
    REQUIRES driver usb esp_psram
)
