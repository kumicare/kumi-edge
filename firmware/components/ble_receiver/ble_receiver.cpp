#include "ble_receiver.hpp"
#include "service_data.hpp"

#include "esp_timer.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"

#include <cstring>

#if !CONFIG_BT_NIMBLE_ROLE_OBSERVER || CONFIG_BT_NIMBLE_ROLE_CENTRAL ||                            \
    CONFIG_BT_NIMBLE_ROLE_PERIPHERAL || CONFIG_BT_NIMBLE_ROLE_BROADCASTER
#error "Enable only the NimBLE observer role"
#endif
#if CONFIG_BT_NIMBLE_EXT_ADV
#error "CONFIG_BT_NIMBLE_EXT_ADV reports advertisements as another event type"
#endif
#if CONFIG_BT_NIMBLE_HOST_QUEUE_CONG_CHECK
#error "CONFIG_BT_NIMBLE_HOST_QUEUE_CONG_CHECK drops new frames of a known device"
#endif
#if CONFIG_BT_NIMBLE_LOG_LEVEL_DEBUG
#error "CONFIG_BT_NIMBLE_LOG_LEVEL_DEBUG can print raw advertisements"
#endif

namespace kumi {
namespace ble {
namespace {

constexpr std::uint16_t kScanSlots = 0x50; // 50 ms in units of 0.625 ms

// NimBLE's sync and reset callbacks have no user argument.
std::atomic<BleReceiver *> active{nullptr};
ble_npl_callout heartbeat{};

bool arm_heartbeat() {
    return ble_npl_callout_reset(&heartbeat, ble_npl_time_ms_to_ticks32(kHeartbeatMs)) ==
           BLE_NPL_OK;
}

} // namespace

bool BleReceiver::begin() {
    BleReceiver *none = nullptr;
    if (!active.compare_exchange_strong(none, this))
        return false;
    queue_ = xQueueCreateStatic(kQueueLength, sizeof(Sample), queue_storage_, &queue_control_);
    if (!queue_ || nimble_port_init() != ESP_OK)
        return false;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.reset_cb = on_reset;
    // The timer only posts to the host's event queue. The host task runs on_heartbeat().
    if (ble_npl_callout_init(&heartbeat, nimble_port_get_dflt_eventq(), on_heartbeat, this) != 0 ||
        !arm_heartbeat())
        return false;
    // nimble_port_freertos_init() would abort if the task cannot be created.
    return esp_nimble_enable(reinterpret_cast<void *>(host_task)) == ESP_OK;
}

void BleReceiver::set_clock(const observation::ClockSnapshot &clock) {
    portENTER_CRITICAL(&lock_);
    clock_ = clock;
    portEXIT_CRITICAL(&lock_);
}

bool BleReceiver::receive(Sample &out, std::uint32_t wait_ms) {
    return queue_ && xQueueReceive(queue_, &out, pdMS_TO_TICKS(wait_ms)) == pdTRUE;
}

Status BleReceiver::status() const {
    Status out;
    out.host_beats = host_beats_.load();
    out.scanning = ble_gap_disc_active() != 0;
    out.advertisements = advertisements_.load();
    out.rejected = rejected_.load();
    out.dropped = dropped_.load();
    out.scan_starts = scan_starts_.load();
    out.host_resets = host_resets_.load();
    out.scan_error = scan_error_.load();
    return out;
}

void BleReceiver::host_task(void *) {
    nimble_port_run();
    // Not expected: nothing stops the host. The heartbeat ends with this task.
    nimble_port_freertos_deinit();
}

// After every start and every reset, once the controller answers.
void BleReceiver::on_sync() { active.load()->start_scan(); }

void BleReceiver::on_reset(int) { ++active.load()->host_resets_; }

// The scan can end without a reset, and starting it can fail. Checking the state here
// covers both, so BLE_GAP_EVENT_DISC_COMPLETE needs no handling.
void BleReceiver::on_heartbeat(ble_npl_event *event) {
    auto *self = static_cast<BleReceiver *>(ble_npl_event_get_arg(event));
    ++self->host_beats_;
    if (ble_hs_synced() && !ble_gap_disc_active())
        self->start_scan();
    arm_heartbeat(); // if this fails the beats stop, which reads as a dead host
}

void BleReceiver::start_scan() {
    ble_gap_disc_params params{};
    params.passive = 1;
    params.itvl = params.window = kScanSlots;
    params.filter_duplicates = 0; // the controller may filter by device, not by content
    const int error =
        ble_gap_disc(BLE_OWN_ADDR_PUBLIC, BLE_HS_FOREVER, &params, on_gap_event, this);
    scan_error_ = error;
    if (error == 0)
        ++scan_starts_;
}

int BleReceiver::on_gap_event(ble_gap_event *event, void *self) {
    if (event->type == BLE_GAP_EVENT_DISC)
        static_cast<BleReceiver *>(self)->handle_advertisement(
            event->disc.data, event->disc.length_data, event->disc.rssi);
    return 0;
}

void BleReceiver::handle_advertisement(const std::uint8_t *data, std::size_t size,
                                       std::int8_t rssi) {
    ++advertisements_;
    const ServiceData frame = find_door_service(data, size);
    if (!frame.bytes)
        return;
    if (frame.size < DoorDecoder::kMinFrameSize || frame.size > kMaxServiceData) {
        ++rejected_;
        return;
    }
    Sample sample;
    portENTER_CRITICAL(&lock_);
    sample.monotonic_ms = static_cast<std::uint64_t>(esp_timer_get_time()) / 1000;
    sample.clock = clock_;
    portEXIT_CRITICAL(&lock_);
    sample.rssi_dbm = rssi;
    sample.size = static_cast<std::uint8_t>(frame.size);
    std::memcpy(sample.data, frame.bytes, frame.size);
    if (xQueueSend(queue_, &sample, 0) != pdTRUE)
        ++dropped_;
}

} // namespace ble
} // namespace kumi
