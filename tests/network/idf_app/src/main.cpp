#include "connectivity.hpp"
#include "esp_network.hpp"

namespace {
kumi::network::EspNetwork network{"time.example.invalid"};
} // namespace

extern "C" void app_main() {
    // Compile-and-link check only. With no SSID the state machine stays in its
    // empty_ssid fault and never starts the radio.
    static kumi::connectivity::Connectivity connectivity(network.wifi(), network.clock(), {});
    if (network.begin())
        connectivity.tick();
}
