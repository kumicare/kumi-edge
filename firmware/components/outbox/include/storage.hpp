#pragma once
#include <cstddef>
#include <cstdint>

namespace kumi {

// Injected durable storage. Implementations must stay inside the outbox region
// and must never erase user NVS or unrelated partitions.
class Storage {
  public:
    virtual ~Storage() = default;
    Storage(const Storage &) = delete;
    Storage &operator=(const Storage &) = delete;

    virtual size_t size() const = 0;
    virtual size_t sector_size() const = 0;
    virtual bool read(size_t offset, uint8_t *dst, size_t len) = 0;
    virtual bool write(size_t offset, const uint8_t *src, size_t len) = 0;
    virtual bool erase_sector(size_t sector_index) = 0;

  protected:
    Storage() = default;
};

} // namespace kumi
