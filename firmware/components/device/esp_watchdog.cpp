#include "esp_watchdog.hpp"

#include "esp_task_wdt.h"

namespace kumi {
namespace device {

void EspTaskWatchdog::arm(Millis timeout_ms) {
    const std::uint32_t timeout = timeout_ms == 0 ? 1 : static_cast<std::uint32_t>(timeout_ms);
    esp_task_wdt_config_t config{};
    config.timeout_ms = timeout;
    config.idle_core_mask = 0;
    config.trigger_panic = true;
    if (esp_task_wdt_reconfigure(&config) != ESP_OK)
        esp_task_wdt_init(&config);
    if (esp_task_wdt_add(nullptr) == ESP_OK)
        armed_ = true;
}

void EspTaskWatchdog::feed() {
    if (armed_)
        esp_task_wdt_reset();
}

bool EspTaskWatchdog::expired() const {
    // Hardware expiry resets the chip; a live caller can only report armed.
    return false;
}

} // namespace device
} // namespace kumi
