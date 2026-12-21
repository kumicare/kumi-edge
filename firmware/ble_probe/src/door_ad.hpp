#pragma once
#include <cstddef>
#include <cstdint>

struct ServiceData {
    const uint8_t *bytes;
    size_t size;
};

// The length byte counts the type and value, excluding the length byte itself.
// Return MiBeacon service data only, independent of AD field order and RSSI.
inline ServiceData door_service(const uint8_t *p, size_t left) {
    while (left) {
        const size_t n = p[0];
        if (!n || n >= left)
            break;
        if (n >= 8 && p[1] == 0x16 && p[2] == 0x95 && p[3] == 0xfe && p[6] == 0x8b &&
            p[7] == 0x09) {
            return {p + 4, n - 3};
        }
        p += n + 1;
        left -= n + 1;
    }
    return {nullptr, 0};
}
