#include "ble_receiver.hpp"

#include "nvs_flash.h"

#include <cstdio>

namespace {
kumi::ble::BleReceiver receiver;
} // namespace

// Compile-and-link check. It has no key, so it only counts frames and prints no payload.
extern "C" void app_main() {
    // An existing NVS is never erased, also not after an error.
    if (nvs_flash_init() != ESP_OK || !receiver.begin()) {
        std::printf("SMOKE begin=failed board_execution=pending\n");
        return;
    }
    std::uint32_t samples = 0, beats = 0;
    while (true) {
        kumi::ble::Sample sample;
        if (receiver.receive(sample, 250))
            ++samples;
        const kumi::ble::Status status = receiver.status();
        if (status.host_beats != beats) {
            beats = status.host_beats;
            std::printf("SMOKE beats=%u scanning=%d samples=%u dropped=%u\n",
                        static_cast<unsigned>(beats), status.scanning,
                        static_cast<unsigned>(samples), static_cast<unsigned>(status.dropped));
        }
    }
}
