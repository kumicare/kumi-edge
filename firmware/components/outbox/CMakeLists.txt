idf_component_register(
    SRCS "outbox.cpp" "esp_partition_storage.cpp"
    INCLUDE_DIRS "include"
    REQUIRES esp_partition
)
