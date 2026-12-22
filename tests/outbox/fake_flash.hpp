#pragma once
#include "storage.hpp"
#include <cstddef>
#include <cstdint>
#include <vector>

namespace kumi {

// Host NOR-flash model. Writes may only clear bits. User NVS is a separate
// sentinel region that the outbox Storage view never covers.
class FakeFlash : public Storage {
  public:
    static constexpr size_t kDefaultSize = 64 * 1024;
    static constexpr size_t kDefaultSector = 4096;
    static constexpr size_t kUserNvsSize = 4096;

    explicit FakeFlash(size_t size = kDefaultSize, size_t sector_size = kDefaultSector);

    size_t size() const override { return data_.size(); }
    size_t sector_size() const override { return sector_size_; }
    bool read(size_t offset, uint8_t *dst, size_t len) override;
    bool write(size_t offset, const uint8_t *src, size_t len) override;
    bool erase_sector(size_t sector_index) override;

    void reset_erased();
    void restore_bytes(const std::vector<uint8_t> &bytes);
    void tear_next_write_after(size_t bytes);
    void fail_writes_after(int successful_writes);
    void clear_faults();

    uint32_t erase_ops() const { return erase_ops_; }
    const std::vector<uint8_t> &bytes() const { return data_; }
    const std::vector<uint8_t> &user_nvs() const { return user_nvs_; }
    bool user_nvs_intact() const;

  private:
    size_t sector_size_;
    std::vector<uint8_t> data_;
    std::vector<uint8_t> user_nvs_;
    size_t tear_after_ = static_cast<size_t>(-1);
    int writes_until_fail_ = -1;
    uint32_t erase_ops_ = 0;
};

} // namespace kumi
