#pragma once
#include "observation.hpp"

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace kumi {
namespace ble {

// A 31-byte legacy advertisement without the AD length, AD type and UUID.
constexpr std::size_t kMaxServiceData = 27;
static_assert(kMaxServiceData <= DoorDecoder::kMaxFrameSize, "the decoder must accept it");

// One received advertisement, copied by value through the queue.
struct Sample {
    std::uint64_t monotonic_ms = 0; // in the BLE callback
    observation::ClockSnapshot clock{};
    std::int8_t rssi_dbm = 0;
    std::uint8_t size = 0;
    std::uint8_t data[kMaxServiceData]{};

    // Input for ObservationWriter::write(). Points into this sample.
    observation::Reception reception() const {
        observation::Reception out;
        out.service_data = data;
        out.service_data_len = size;
        out.monotonic_ms = monotonic_ms;
        out.rssi_dbm = rssi_dbm;
        out.clock = clock;
        out.source = observation::Source::XiaomiBle;
        return out;
    }
};
static_assert(std::is_trivially_copyable<Sample>::value, "FreeRTOS queues copy bytes");
static_assert(sizeof(Sample) <= 128, "sample queue RAM budget");

} // namespace ble
} // namespace kumi
