#include "esp_mqtt_transport.hpp"
#include "esp_partition_storage.hpp"
#include "outbox.hpp"
#include "publisher.hpp"

namespace {
kumi::EspPartitionStorage storage;
kumi::Outbox outbox(storage, kumi::Outbox::Config{});
kumi::publisher::EspMqttTransport transport;
kumi::publisher::EspMonotonicClock monotonic_clock;
} // namespace

extern "C" void app_main() {
    // Compile-and-link check only. With no provisioning the publisher must stay
    // in its terminal configuration state and never open a connection.
    static kumi::publisher::Publisher publisher(outbox, transport, monotonic_clock,
                                                kumi::publisher::BrokerConfig{},
                                                kumi::publisher::TopicIdentity{});
    (void)storage.bind();
    (void)outbox.open();
    (void)transport.begin();
    publisher.tick(false);
}
