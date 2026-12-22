#include "device.hpp"
#include "esp_watchdog.hpp"

namespace {
kumi::device::DeviceConfig config;
kumi::device::EspTaskWatchdog watchdog;
} // namespace

extern "C" void app_main() {
    kumi::device::ProvisioningInput empty;
    // Compile-and-link check only. Empty provisioning must be rejected.
    const auto error = config.load(empty);
    (void)error;
    (void)watchdog;
}
