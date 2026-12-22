#pragma once
#include "ble_receiver.hpp"
#include "pipeline.hpp"

#include <cstring>

namespace kumi {
namespace edge {

// The BLE receiver as the pipeline sees it.
class BleRadio final : public pipeline::Radio {
  public:
    explicit BleRadio(ble::BleReceiver &receiver) : receiver_(receiver) {}

    bool start() override { return receiver_.begin(); }
    bool pop(pipeline::Sample *out) override {
        ble::Sample sample;
        if (!receiver_.receive(sample))
            return false;
        *out = {};
        std::memcpy(out->data, sample.data, sample.size);
        out->len = sample.size;
        out->rssi_dbm = sample.rssi_dbm;
        out->monotonic_ms = sample.monotonic_ms;
        out->clock = sample.clock;
        return true;
    }
    void set_clock(const observation::ClockSnapshot &clock) override { receiver_.set_clock(clock); }
    pipeline::RadioStatus status() const override {
        const ble::Status status = receiver_.status();
        return {status.host_beats, status.scanning, status.dropped};
    }

  private:
    static_assert(ble::kMaxServiceData == pipeline::kMaxFrameLen, "a sample must fit");

    ble::BleReceiver &receiver_;
};

} // namespace edge
} // namespace kumi
