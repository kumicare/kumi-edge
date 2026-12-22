#pragma once
#include "sample.hpp"

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#include <atomic>
#include <cstddef>
#include <cstdint>

struct ble_gap_event;
struct ble_npl_event;

namespace kumi {
namespace ble {

constexpr std::size_t kQueueLength = 32;
constexpr std::uint32_t kHeartbeatMs = 1000;

// Counters start at 0 at boot and wrap.
struct Status {
    // Grows about once per kHeartbeatMs, only while the NimBLE host task handles events.
    // It does not depend on any advertisement.
    std::uint32_t host_beats = 0;
    bool scanning = false;            // NimBLE's own state. Stays true if the host task hangs.
    std::uint32_t advertisements = 0; // from any device
    std::uint32_t rejected = 0;       // from this door sensor model, but of unusable length
    std::uint32_t dropped = 0;        // lost because the sample queue was full
    std::uint32_t scan_starts = 0;    // more than 1 means the scan ended and was restarted
    std::uint32_t host_resets = 0;
    int scan_error = 0; // NimBLE code of the last scan start, 0 if it worked
};

// Passive scan for MCCGQ02HL advertisements. The NimBLE callback filters, copies and
// enqueues without waiting. Decoding belongs to the owner task.
//
// NimBLE is global, so only one object can start. Allocate statically and never destroy.
class BleReceiver {
  public:
    BleReceiver() = default;
    BleReceiver(const BleReceiver &) = delete;
    BleReceiver &operator=(const BleReceiver &) = delete;

    // Starts the controller, the host task and the scan. Call once, after
    // nvs_flash_init(). After false, only a reboot can try again.
    bool begin();

    // Clock mapping for frames received from now on. Pass {} as soon as it is invalid.
    void set_clock(const observation::ClockSnapshot &clock);

    // Takes the oldest sample, waiting at most wait_ms (rounded down to ticks).
    bool receive(Sample &out, std::uint32_t wait_ms = 0);

    Status status() const;

  private:
    // All of these run in the NimBLE host task.
    static void host_task(void *);
    static void on_sync();
    static void on_reset(int reason);
    static void on_heartbeat(ble_npl_event *event);
    static int on_gap_event(ble_gap_event *event, void *self);
    void start_scan();
    void handle_advertisement(const std::uint8_t *data, std::size_t size, std::int8_t rssi);

    portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
    observation::ClockSnapshot clock_{}; // guarded by lock_

    QueueHandle_t queue_ = nullptr; // set by begin() before the host task exists
    StaticQueue_t queue_control_{};
    std::uint8_t queue_storage_[kQueueLength * sizeof(Sample)]{};

    std::atomic<std::uint32_t> host_beats_{0};
    std::atomic<std::uint32_t> advertisements_{0};
    std::atomic<std::uint32_t> rejected_{0};
    std::atomic<std::uint32_t> dropped_{0};
    std::atomic<std::uint32_t> scan_starts_{0};
    std::atomic<std::uint32_t> host_resets_{0};
    std::atomic<int> scan_error_{0};
};

} // namespace ble
} // namespace kumi
