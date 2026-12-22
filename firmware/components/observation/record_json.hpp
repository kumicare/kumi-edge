#pragma once
// Internal to the component. Only ObservationWriter may state that a frame was
// authenticated, so this header is not in the public include directory.
#include "observation.hpp"

namespace kumi {
namespace observation {

constexpr std::size_t kUtcLen = 24; // 2026-01-01T00:00:01.000Z

struct Fields {
    const char *observation_id = nullptr;
    const char *device_id = nullptr;
    const char *gateway_id = nullptr;
    const char *boot_id = nullptr;
    std::uint64_t boot_counter = 0;
    std::uint32_t sequence = 0;
    DoorEvent event = DoorEvent::Open;
    const char *observed_at = nullptr; // null means UNSYNCED
    std::uint64_t monotonic_ms = 0;
    int rssi_dbm = 0;
    const std::uint8_t *digest = nullptr; // kDigestLen bytes
    std::uint8_t frame_counter = 0;
    std::uint32_t extended_counter = 0;
    Source source = Source::Unspecified;
};

// Writes compact JSON without a NUL. Returns the length, or 0 if `capacity` is
// too small. Never writes past `capacity`. Fields must already be validated.
std::size_t serialize(const Fields &fields, std::uint8_t *out, std::size_t capacity);

// Reception time in UTC. False if the snapshot does not cover that moment.
bool reception_utc(const ClockSnapshot &clock, std::uint64_t reception_ms, char out[kUtcLen + 1]);

} // namespace observation
} // namespace kumi
