idf_component_register(
    SRCS "esp_network.cpp" "esp_wifi_adapter.cpp" "esp_sntp_clock.cpp"
    INCLUDE_DIRS "include"
    REQUIRES connectivity esp_event esp_netif freertos
    PRIV_REQUIRES esp_timer esp_wifi log lwip
)
