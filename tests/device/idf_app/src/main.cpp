#include "device.hpp"
#include "esp_watchdog.hpp"

extern "C" void app_main() {
    kumi::device::DeviceConfig config;
    kumi::device::ProvisioningInput empty;
    // Compile-and-link check only. Empty provisioning must be rejected.
    const auto error = config.load(empty);
    (void)error;
    kumi::device::EspTaskWatchdog watchdog;
    (void)watchdog;
}
