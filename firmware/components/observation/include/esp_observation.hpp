#pragma once
#include "observation.hpp"

namespace kumi {
namespace observation {

// ESP-IDF hardware RNG. Its output is only guaranteed random while Wi-Fi or
// Bluetooth is running, so start the BLE host before ObservationWriter::begin().
class EspRandomSource : public RandomSource {
  public:
    bool fill(std::uint8_t *out, std::size_t len) override;
};

class PsaSha256 : public Sha256 {
  public:
    bool digest(const std::uint8_t *data, std::size_t len, std::uint8_t out[kDigestLen]) override;
};

} // namespace observation
} // namespace kumi
