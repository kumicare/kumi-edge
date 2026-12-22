idf_component_register(
    SRCS "publisher.cpp" "esp_mqtt_transport.cpp"
    INCLUDE_DIRS "include"
    REQUIRES outbox mqtt esp_event freertos
    PRIV_REQUIRES esp-tls esp_timer mbedtls
)
