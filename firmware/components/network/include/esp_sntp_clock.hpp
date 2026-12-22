#pragma once
#include "connectivity.hpp"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <cstdint>

struct timeval;

namespace kumi {
namespace network {

// ClockAdapter over esp_timer and lwIP SNTP. lwIP has one global SNTP client, so
// create only one of these. Allocate statically and never destroy.
class EspSntpClock : public connectivity::ClockAdapter {
  public:
    // server is a borrowed host name or address. It must outlive this object.
    explicit EspSntpClock(const char *server) : server_(server) {}

    connectivity::Millis monotonic_ms() const override;
    connectivity::ClockObservation sync_status() const override;
    void cancel_sync() override;

  protected:
    void start_sync(connectivity::Attempt attempt) override;

  private:
    friend class EspNetwork;

    static void on_sync(timeval *time);

    void want(connectivity::Attempt attempt);
    void completed(connectivity::Millis at);
    void fail(connectivity::Attempt attempt);

    // Worker only. These may block.
    void work();
    bool start_client();
    bool stop_client();

    const char *const server_;

    mutable portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
    // Guarded by lock_.
    connectivity::Attempt wanted_ = 0; // set by the owner
    connectivity::Attempt live_ = 0;   // set by the worker once the old client is gone
    connectivity::SyncStatus sync_ = connectivity::SyncStatus::pending; // for wanted_
    connectivity::Millis completed_at_ = 0;

    // Worker only.
    connectivity::Attempt handled_ = 0;
    bool client_running_ = false;

    TaskHandle_t worker_ = nullptr; // set once by EspNetwork::begin()
};

} // namespace network
} // namespace kumi
