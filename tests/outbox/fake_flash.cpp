#include "fake_flash.hpp"

#include <algorithm>
#include <cstring>

namespace kumi {

FakeFlash::FakeFlash(size_t size, size_t sector_size)
    : sector_size_(sector_size), data_(size, 0xFF), user_nvs_(kUserNvsSize, 0xA5) {}

void FakeFlash::restore_bytes(const std::vector<uint8_t> &bytes) {
    if (bytes.size() == data_.size())
        data_ = bytes;
    clear_faults();
}

void FakeFlash::reset_erased() {
    std::fill(data_.begin(), data_.end(), 0xFF);
    std::fill(user_nvs_.begin(), user_nvs_.end(), 0xA5);
    erase_ops_ = 0;
    clear_faults();
}

void FakeFlash::tear_next_write_after(size_t bytes) { tear_after_ = bytes; }

void FakeFlash::fail_writes_after(int successful_writes) { writes_until_fail_ = successful_writes; }

void FakeFlash::clear_faults() {
    tear_after_ = static_cast<size_t>(-1);
    writes_until_fail_ = -1;
}

bool FakeFlash::user_nvs_intact() const {
    for (uint8_t value : user_nvs_) {
        if (value != 0xA5)
            return false;
    }
    return true;
}

bool FakeFlash::read(size_t offset, uint8_t *dst, size_t len) {
    if ((!dst && len) || offset + len > data_.size())
        return false;
    if (len)
        std::memcpy(dst, data_.data() + offset, len);
    return true;
}

bool FakeFlash::write(size_t offset, const uint8_t *src, size_t len) {
    if ((!src && len) || offset + len > data_.size())
        return false;
    if (writes_until_fail_ == 0)
        return false;
    size_t writable = len;
    bool torn = false;
    if (tear_after_ != static_cast<size_t>(-1)) {
        writable = tear_after_ < len ? tear_after_ : len;
        torn = writable < len;
        tear_after_ = static_cast<size_t>(-1);
    }
    for (size_t i = 0; i < writable; ++i)
        data_[offset + i] = static_cast<uint8_t>(data_[offset + i] & src[i]);
    if (writes_until_fail_ > 0)
        --writes_until_fail_;
    return !torn;
}

bool FakeFlash::erase_sector(size_t sector_index) {
    const size_t offset = sector_index * sector_size_;
    if (offset + sector_size_ > data_.size())
        return false;
    std::memset(data_.data() + offset, 0xFF, sector_size_);
    ++erase_ops_;
    return true;
}

} // namespace kumi
