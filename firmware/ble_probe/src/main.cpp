#include "door_ad.hpp"
#include "nvs_flash.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "esp_timer.h"
#include "psa/crypto.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include <atomic>
#include <cstdio>
#include <cstring>

namespace {
struct Sample {
    int rssi;
    uint8_t length;
    uint8_t data[31];
};
QueueHandle_t samples;
std::atomic<unsigned> dropped{}, seen{};

int receive(ble_gap_event *event, void *) {
    if (event->type != BLE_GAP_EVENT_DISC)
        return 0;
    ++seen;
    const auto &adv = event->disc;
    const auto data = door_service(adv.data, adv.length_data);
    Sample s{};
    if (!data.bytes || data.size > sizeof(s.data))
        return 0;
    s.length = data.size;
    s.rssi = adv.rssi;
    memcpy(s.data, data.bytes, s.length);
    if (xQueueSend(samples, &s, 0) != pdTRUE)
        ++dropped;
    return 0;
}

void start_scan() {
    ble_gap_disc_params params{};
    params.passive = 1;
    params.itvl = params.window = 0x50;
    params.filter_duplicates = 0;
    const int rc = ble_gap_disc(BLE_OWN_ADDR_PUBLIC, BLE_HS_FOREVER, &params, receive, nullptr);
    printf("SCAN %s %d\n", CONFIG_IDF_TARGET, rc);
}

void host(void *) {
    nimble_port_run();
    nimble_port_freertos_deinit();
}
} // namespace

extern "C" void app_main() {
    // Do not erase a pre-existing NVS on initialization failure.
    ESP_ERROR_CHECK(nvs_flash_init());
    if (psa_crypto_init() != PSA_SUCCESS)
        abort();
    samples = xQueueCreate(32, sizeof(Sample));
    if (!samples)
        abort();
    ESP_ERROR_CHECK(nimble_port_init());
    ble_hs_cfg.sync_cb = start_scan;
    nimble_port_freertos_init(host);
    int64_t next = 0;
    while (true) {
        Sample s{};
        if (xQueueReceive(samples, &s, pdMS_TO_TICKS(250))) {
            uint8_t hash[32];
            size_t length = 0;
            if (psa_hash_compute(PSA_ALG_SHA_256, s.data, s.length, hash, sizeof(hash), &length) !=
                    PSA_SUCCESS ||
                length != 32) {
                ++dropped;
                continue;
            }
            // A short-lived frame fingerprint, never the payload or advertiser address.
            printf("FRAME %s ", CONFIG_IDF_TARGET);
            for (int i = 0; i < 12; ++i)
                printf("%02x", hash[i]);
            printf(" %d\n", s.rssi);
        }
        const auto now = esp_timer_get_time();
        if (now >= next) {
            printf("HEALTH %s %d %u %u\n", CONFIG_IDF_TARGET, ble_gap_disc_active(), seen.load(),
                   dropped.load());
            next = now + 5000000;
        }
    }
}
