idf_component_register(
    SRCS "observation.cpp" "record_json.cpp" "esp_observation.cpp"
    INCLUDE_DIRS "include"
    REQUIRES door_decoder outbox
    PRIV_REQUIRES mbedtls esp_hw_support
)
