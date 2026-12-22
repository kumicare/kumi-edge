#pragma once
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <cstdint>

namespace kumi {
namespace network {

// Worker task only. Polls, because each wait is short, rare and bounded.
template <typename Condition> bool wait_until(Condition condition, std::uint32_t limit_ms) {
    constexpr std::uint32_t kPollMs = 10;
    for (std::uint32_t waited = 0; !condition(); waited += kPollMs) {
        if (waited >= limit_ms)
            return false;
        vTaskDelay(pdMS_TO_TICKS(kPollMs));
    }
    return true;
}

} // namespace network
} // namespace kumi
