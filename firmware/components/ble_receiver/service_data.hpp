#pragma once
#include <cstddef>
#include <cstdint>

namespace kumi {
namespace ble {

struct ServiceData {
    const std::uint8_t *bytes;
    std::size_t size;
};

// MCCGQ02HL service data after the 0xFE95 UUID, or {nullptr, 0}. The length byte of an
// AD field counts its type and value. Same rules as ble_probe/src/door_ad.hpp; a host
// test keeps the two equal.
inline ServiceData find_door_service(const std::uint8_t *p, std::size_t left) {
    while (left) {
        const std::size_t n = p[0];
        if (!n || n >= left)
            break;
        if (n >= 8 && p[1] == 0x16 && p[2] == 0x95 && p[3] == 0xfe && p[6] == 0x8b && p[7] == 0x09)
            return {p + 4, n - 3};
        p += n + 1;
        left -= n + 1;
    }
    return {nullptr, 0};
}

} // namespace ble
} // namespace kumi
