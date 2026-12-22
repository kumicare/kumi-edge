#pragma once
#include "connectivity.hpp"

#include "esp_event.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace kumi {
namespace network {

// WifiAdapter over esp_wifi, station only. Allocate statically and never destroy.
//
// Wi-Fi and IP events do not say which attempt caused them. The worker therefore
// stops the radio and drains the event loop between attempts, and events count
// only while live_ and wanted_ name the same attempt.
class EspWifiAdapter : public connectivity::WifiAdapter {
  public:
    EspWifiAdapter() = default;

    connectivity::LinkObservation status() const override;
    void cancel() override;

  protected:
    void start(connectivity::Attempt attempt, connectivity::Credentials credentials) override;

  private:
    friend class EspNetwork;

    static constexpr std::size_t kSubscriptions = 6;

    static void on_event(void *self, esp_event_base_t base, std::int32_t id, void *data);
    void handle(esp_event_base_t base, std::int32_t id, const void *data);

    void want(connectivity::Attempt attempt, connectivity::Credentials credentials);
    void settle(connectivity::Attempt attempt, connectivity::LinkStatus result);

    // Worker only. These may block.
    void work();
    bool set_up();
    bool tear_down();
    bool drain_events();
    bool address_and_link_present() const;
    connectivity::LinkStatus connect(connectivity::Credentials credentials);

    mutable portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
    // Guarded by lock_.
    connectivity::Attempt wanted_ = 0; // set by the owner
    connectivity::Attempt live_ = 0;   // set by the worker once older events are drained
    connectivity::Credentials credentials_{};
    // For wanted_. Offline and bad_credentials are final until the next attempt.
    connectivity::LinkStatus link_ = connectivity::LinkStatus::offline;
    bool associated_ = false;

    std::atomic<bool> stop_seen_{false};
    std::atomic<std::uint32_t> fence_seen_{0};

    // Worker only.
    connectivity::Attempt handled_ = 0;
    std::uint32_t fence_sent_ = 0;
    std::size_t subscribed_ = 0;
    bool driver_ready_ = false;
    bool radio_used_ = false; // since the last complete tear_down()
    esp_netif_t *netif_ = nullptr;

    TaskHandle_t worker_ = nullptr; // set once by EspNetwork::begin()
};

} // namespace network
} // namespace kumi
