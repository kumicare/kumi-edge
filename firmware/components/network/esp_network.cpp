#include "esp_network.hpp"

#include "esp_event.h"
#include "esp_netif.h"

namespace kumi {
namespace network {
namespace {

constexpr std::uint32_t kLinkCheckMs = 5000;

} // namespace

bool EspNetwork::begin() {
    if (worker_)
        return true;
    if (esp_netif_init() != ESP_OK)
        return false;
    const esp_err_t loop = esp_event_loop_create_default();
    if (loop != ESP_OK && loop != ESP_ERR_INVALID_STATE) // the application may have created it
        return false;
    worker_ = xTaskCreateStatic(worker_entry, "kumi_net", kWorkerStackBytes, this, kWorkerPriority,
                                worker_stack_, &worker_storage_);
    wifi_.worker_ = worker_;
    clock_.worker_ = worker_;
    return worker_ != nullptr;
}

void EspNetwork::worker_entry(void *self) {
    auto &network = *static_cast<EspNetwork *>(self);
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(kLinkCheckMs));
        network.clock_.work(); // first: stop SNTP before the interface goes away
        network.wifi_.work();
    }
}

} // namespace network
} // namespace kumi
