#pragma once
#include "storage.hpp"

namespace kumi {
namespace pipeline {

// Freezes the outbox partition after the first failed operation, until rearm().
//
// Outbox needs this in two cases. A header that could not be read looks like a
// blank bank, and open() would then erase the records in it. A slot whose write
// failed half way is still the next free slot, and another record written over it
// is damaged without an error. Reads stay allowed. The only way on is a new
// Outbox::open(), which reads the real state from flash.
class GuardedStorage final : public Storage {
  public:
    explicit GuardedStorage(Storage &flash) : flash_(flash) {}

    void rearm() { faulted_ = false; }
    bool faulted() const { return faulted_; }

    std::size_t size() const override { return flash_.size(); }
    std::size_t sector_size() const override { return flash_.sector_size(); }
    bool read(std::size_t offset, std::uint8_t *dst, std::size_t len) override {
        return note(flash_.read(offset, dst, len));
    }
    bool write(std::size_t offset, const std::uint8_t *src, std::size_t len) override {
        return !faulted_ && note(flash_.write(offset, src, len));
    }
    bool erase_sector(std::size_t sector) override {
        return !faulted_ && note(flash_.erase_sector(sector));
    }

  private:
    bool note(bool ok) {
        faulted_ = faulted_ || !ok;
        return ok;
    }

    Storage &flash_;
    bool faulted_ = false;
};

} // namespace pipeline
} // namespace kumi
