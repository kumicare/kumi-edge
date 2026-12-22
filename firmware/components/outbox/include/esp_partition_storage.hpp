#pragma once
#include "storage.hpp"
#include "esp_partition.h"

namespace kumi {

// ESP-IDF partition adapter. Binds a dedicated data partition by label.
// Does not open, write, or erase the default NVS partition.
class EspPartitionStorage : public Storage {
  public:
    static constexpr const char *kDefaultLabel = "kumi_outbox";

    EspPartitionStorage() = default;

    bool bind(const char *label = kDefaultLabel);

    size_t size() const override;
    size_t sector_size() const override;
    bool read(size_t offset, uint8_t *dst, size_t len) override;
    bool write(size_t offset, const uint8_t *src, size_t len) override;
    bool erase_sector(size_t sector_index) override;

  private:
    const esp_partition_t *partition_ = nullptr;
};

} // namespace kumi
