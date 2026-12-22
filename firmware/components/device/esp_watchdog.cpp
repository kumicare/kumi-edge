#include "esp_watchdog.hpp"

#include "esp_task_wdt.h"
#include "sdkconfig.h"

namespace kumi {
namespace device {
namespace {

std::uint32_t idle_core_mask() {
    std::uint32_t mask = 0;
#if CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0
    mask |= 1u << 0;
#endif
#if defined(CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU1) && CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU1
    mask |= 1u << 1;
#endif
    return mask;
}

} // namespace

bool EspTaskWatchdog::arm(Millis timeout_ms) {
    const std::uint32_t timeout = timeout_ms == 0 ? 1 : static_cast<std::uint32_t>(timeout_ms);
    esp_task_wdt_config_t config{};
    config.timeout_ms = timeout;
    config.idle_core_mask = idle_core_mask();
    config.trigger_panic = true;

    esp_err_t err = esp_task_wdt_reconfigure(&config);
    if (err == ESP_ERR_INVALID_STATE) {
        err = esp_task_wdt_init(&config);
        if (err == ESP_ERR_INVALID_STATE)
            err = esp_task_wdt_reconfigure(&config);
    }
    if (err != ESP_OK) {
        armed_ = false;
        return false;
    }

    err = esp_task_wdt_add(nullptr);
    armed_ = err == ESP_OK || esp_task_wdt_status(nullptr) == ESP_OK;
    return armed_;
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
