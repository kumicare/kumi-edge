idf_component_register(
    SRCS "settings.cpp" "esp_nvs_store.cpp"
    INCLUDE_DIRS "include"
    REQUIRES device nvs_flash
)
