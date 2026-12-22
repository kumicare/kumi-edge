idf_component_register(
    SRCS "device.cpp" "esp_watchdog.cpp"
    INCLUDE_DIRS "include"
    REQUIRES esp_system
)
