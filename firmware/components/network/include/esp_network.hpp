#pragma once
#include "esp_sntp_clock.hpp"
#include "esp_wifi_adapter.hpp"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <cstdint>

namespace kumi {
namespace network {

// Both adapters and the one worker task that makes their blocking calls.
// Allocate statically and never destroy.
class EspNetwork {
  public:
    // sntp_server is borrowed and must outlive this object.
    explicit EspNetwork(const char *sntp_server) : clock_(sntp_server) {}
    EspNetwork(const EspNetwork &) = delete;
    EspNetwork &operator=(const EspNetwork &) = delete;

    // Starts the TCP/IP stack, the default event loop and the worker. Call at
    // startup, before the first Connectivity::tick(). It may block briefly.
    // It can be called again after a failure.
    bool begin();

    connectivity::WifiAdapter &wifi() { return wifi_; }
    connectivity::ClockAdapter &clock() { return clock_; }

  private:
    static constexpr std::uint32_t kWorkerStackBytes = 4096;
    static constexpr UBaseType_t kWorkerPriority = 4;

    static void worker_entry(void *self);

    EspWifiAdapter wifi_;
    EspSntpClock clock_;

    TaskHandle_t worker_ = nullptr;
    StaticTask_t worker_storage_{};
    StackType_t worker_stack_[kWorkerStackBytes / sizeof(StackType_t)]{};
};

} // namespace network
} // namespace kumi
