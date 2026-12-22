#include "esp_mqtt_transport.hpp"
#include "esp_network.hpp"
#include "esp_nvs_store.hpp"
#include "esp_observation.hpp"
#include "esp_partition_storage.hpp"
#include "esp_watchdog.hpp"
#include "pipeline.hpp"
#include "psa_aes_ccm.hpp"

#include "esp_log.h"

// Compile-and-link check with the real adapters, except for BLE.
namespace {

using namespace kumi;

settings::EspNvsStore store;
EspPartitionStorage flash;
network::EspNetwork net{"time.example.invalid"};
publisher::EspMqttTransport mqtt;

struct NoRadio final : pipeline::Radio {
    bool start() override { return false; }
    bool pop(pipeline::Sample *) override { return false; }
    void set_clock(const observation::ClockSnapshot &) override {}
    pipeline::RadioStatus status() const override { return {}; }
} radio;

struct EspBoard final : pipeline::Board {
    settings::StoreStatus open_store() override {
        (void)flash.bind(); // a missing partition is reported by the outbox
        return store.begin();
    }
    bool start_network() override { return net.begin() && mqtt.begin(); }
} board;

#if CONFIG_IDF_TARGET_ESP32S3
constexpr auto kTarget = settings::BoardTarget::esp32s3;
#else
constexpr auto kTarget = settings::BoardTarget::esp32;
#endif

// Always false. Links everything, yet a board flashed by mistake changes nothing.
volatile bool run = false;

} // namespace

extern "C" void app_main() {
    if (!run)
        return;
    static PsaAesCcm crypto;
    static observation::PsaSha256 sha256;
    static observation::EspRandomSource random;
    static device::EspTaskWatchdog watchdog;
    static settings::ImageBuffer scratch;
    static pipeline::Pipeline owner({board, store, flash, radio, crypto, sha256, random,
                                     net.clock(), net.wifi(), mqtt, watchdog});
    static char text[pipeline::kStatusTextMax];
    owner.start(scratch, kTarget);
    for (;;) {
        if (owner.tick() && pipeline::format_status(owner.status(), text, sizeof(text)))
            ESP_LOGW("kumi", "%s", text);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
