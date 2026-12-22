idf_component_register(
    SRCS "main.cpp" "provisioning.cpp"
    INCLUDE_DIRS "."
    REQUIRES ble_receiver network pipeline
    PRIV_REQUIRES esp_app_format esp_driver_uart esp_timer
)
