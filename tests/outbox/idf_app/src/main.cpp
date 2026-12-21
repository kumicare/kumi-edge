#include "esp_partition_storage.hpp"
#include "outbox.hpp"

extern "C" void app_main() {
    kumi::EspPartitionStorage storage;
    // Compile-and-link check only. Missing partition must not erase user NVS.
    (void)storage.bind(kumi::EspPartitionStorage::kDefaultLabel);
    kumi::Outbox::Config config;
    kumi::Outbox box(storage, config);
    (void)box.open();
}
