#include "esp_nvs_store.hpp"
#include "settings.hpp"

namespace {
kumi::settings::EspNvsStore store;
kumi::settings::ImageBuffer buffer;
kumi::settings::Profile profile;
kumi::settings::RequestParser parser(buffer);
#if CONFIG_IDF_TARGET_ESP32S3
constexpr auto kTarget = kumi::settings::BoardTarget::esp32s3;
#else
constexpr auto kTarget = kumi::settings::BoardTarget::esp32;
#endif
// Always false. Links everything, yet a board flashed by mistake keeps its NVS.
volatile bool touch_nvs = false;
} // namespace

extern "C" void app_main() {
    if (!touch_nvs || store.begin() != kumi::settings::StoreStatus::Ok)
        return;
    (void)kumi::settings::next_boot_counter(store);
    char text[kumi::settings::kReportTextMax];
    (void)kumi::settings::format_report(profile.load(store, buffer, kTarget), text, sizeof(text));
    if (parser.push(0, 0) == kumi::settings::RequestEvent::Ready)
        (void)kumi::settings::save_profile(store, buffer, parser.length(), kTarget);
}
