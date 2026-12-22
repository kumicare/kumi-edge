#pragma once

#include "device.hpp"

namespace kumi {
namespace device {

// ESP-IDF task watchdog adapter. Arm and feed from the same task only.
// Host tests inject a fake Watchdog instead.
class EspTaskWatchdog final : public Watchdog {
  public:
    bool arm(Millis timeout_ms) override;
    void feed() override;
    bool expired() const override;
    bool armed() const { return armed_; }

  private:
    bool armed_{false};
};

} // namespace device
} // namespace kumi
