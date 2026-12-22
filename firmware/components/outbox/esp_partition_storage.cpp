#include "esp_partition_storage.hpp"

#include "esp_partition.h"

namespace kumi {

bool EspPartitionStorage::bind(const char *label) {
    partition_ = nullptr;
    if (!label)
        return false;
    partition_ =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, label);
    return partition_ != nullptr;
}

size_t EspPartitionStorage::size() const { return partition_ ? partition_->size : 0; }

size_t EspPartitionStorage::sector_size() const { return partition_ ? 4096 : 0; }

bool EspPartitionStorage::read(size_t offset, uint8_t *dst, size_t len) {
    if (!partition_ || (!dst && len) || offset + len > partition_->size)
        return false;
    if (len == 0)
        return true;
    return esp_partition_read(partition_, offset, dst, len) == ESP_OK;
}

bool EspPartitionStorage::write(size_t offset, const uint8_t *src, size_t len) {
    if (!partition_ || (!src && len) || offset + len > partition_->size)
        return false;
    if (len == 0)
        return true;
    return esp_partition_write(partition_, offset, src, len) == ESP_OK;
}

bool EspPartitionStorage::erase_sector(size_t sector_index) {
    if (!partition_)
        return false;
    const size_t offset = sector_index * sector_size();
    if (offset + sector_size() > partition_->size)
        return false;
    return esp_partition_erase_range(partition_, offset, sector_size()) == ESP_OK;
}

} // namespace kumi
