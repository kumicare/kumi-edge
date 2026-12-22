#pragma once
#include "aes_ccm.hpp"
#include <cstddef>
#include <cstdint>

namespace kumi {

enum class DoorEvent : uint8_t { Open = 0, Closed = 1, LeftOpen = 2 };

enum class DecodeStatus : uint8_t {
    Ok,
    Truncated,
    WrongProduct,
    AuthFailed,
    UnknownType,
    InvalidArgument,
};

struct DecodeResult {
    DecodeStatus status = DecodeStatus::InvalidArgument;
    DoorEvent event = DoorEvent::Open;
};

// Authenticated MCCGQ02HL MiBeacon decoder. The caller provisions the 16-byte bindkey.
// decode() is synchronous and nonblocking; it does not own the frame or key buffers.
class DoorDecoder {
  public:
    static constexpr uint16_t kProductId = 0x098B;
    static constexpr uint16_t kDoorObjectId = 0x1019;
    static constexpr size_t kKeySize = 16;
    static constexpr size_t kMinFrameSize = 18;
    static constexpr size_t kMaxFrameSize = 64;

    explicit DoorDecoder(AesCcm &crypto) : crypto_(crypto) {}

    DecodeResult decode(const uint8_t *frame, size_t frame_len, const uint8_t *key,
                        size_t key_len) const;

  private:
    AesCcm &crypto_;
};

inline const char *door_event_name(DoorEvent event) {
    switch (event) {
    case DoorEvent::Open:
        return "OPEN";
    case DoorEvent::Closed:
        return "CLOSED";
    case DoorEvent::LeftOpen:
        return "LEFT_OPEN";
    }
    return "UNKNOWN";
}

inline const char *decode_status_name(DecodeStatus status) {
    switch (status) {
    case DecodeStatus::Ok:
        return "OK";
    case DecodeStatus::Truncated:
        return "TRUNCATED";
    case DecodeStatus::WrongProduct:
        return "WRONG_PRODUCT";
    case DecodeStatus::AuthFailed:
        return "AUTH_FAILED";
    case DecodeStatus::UnknownType:
        return "UNKNOWN_TYPE";
    case DecodeStatus::InvalidArgument:
        return "INVALID_ARGUMENT";
    }
    return "INVALID_ARGUMENT";
}

} // namespace kumi
