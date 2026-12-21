#pragma once

#include "device.hpp"

namespace kumi {
namespace device {

// ESP-IDF task watchdog adapter. Host tests inject a fake Watchdog instead.
class EspTaskWatchdog final : public Watchdog {
  public:
    void arm(Millis timeout_ms) override;
    void feed() override;
    bool expired() const override;

  private:
    bool armed_{false};
};

} // namespace device
} // namespace kumi
