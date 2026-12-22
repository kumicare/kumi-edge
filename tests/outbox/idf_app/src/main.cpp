#include "esp_partition_storage.hpp"
#include "outbox.hpp"

extern "C" void app_main() {
    static kumi::EspPartitionStorage storage;
    // Compile-and-link check only. Keep the outbox off the task stack.
    (void)storage.bind(kumi::EspPartitionStorage::kDefaultLabel);
    static kumi::Outbox box(storage, kumi::Outbox::Config{});
    (void)box.open();
}
