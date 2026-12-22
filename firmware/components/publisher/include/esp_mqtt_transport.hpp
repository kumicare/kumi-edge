#pragma once
#include "publisher.hpp"

#include "esp_event.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "mqtt_client.h"

#include <atomic>

namespace kumi {
namespace publisher {

// MqttTransport over esp-mqtt 1.2.0. Allocate statically and never destroy.
//
// esp_mqtt_client_stop() waits for a connect in progress, which can take the
// whole network timeout. A small worker task therefore owns the client, and the
// owner task only leaves it a "wanted connection" note; the newest note wins.
// Each attempt uses a fresh client, so esp-mqtt never holds a message from an
// earlier connection and cannot send a competing copy.
class EspMqttTransport : public MqttTransport {
  public:
    EspMqttTransport() = default;

    // Creates the worker. Call once, before the first Publisher::tick().
    bool begin();

    void disconnect() override;
    PacketId publish(const char *topic, const std::uint8_t *payload,
                     std::size_t payload_len) override;
    bool poll_event(TransportEvent *out) override;

  protected:
    void start_connect(Attempt attempt, const BrokerConfig &config) override;

  private:
    static constexpr UBaseType_t kEventQueueLen = 8;
    static constexpr std::uint32_t kWorkerStackBytes = 4096;
    static constexpr UBaseType_t kWorkerPriority = 4; // below the esp-mqtt task

    static void worker_entry(void *self);
    static void on_event(void *self, esp_event_base_t base, std::int32_t id, void *data);

    void want(Attempt attempt, const BrokerConfig *config);
    void reconcile();
    bool create_client(Attempt attempt, const BrokerConfig &config);
    void destroy_client();
    void post(EventKind kind, PacketId packet_id = 0, std::uint8_t reason_code = 0);

    portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
    // Guarded by lock_.
    Attempt wanted_ = 0;
    BrokerConfig config_{};
    esp_mqtt_client_handle_t publishable_ = nullptr;
    Attempt lost_attempt_ = 0; // newest attempt that lost an event to a full queue

    // Worker only. client_attempt_ is constant while a client's task runs.
    esp_mqtt_client_handle_t client_ = nullptr;
    Attempt client_attempt_ = 0;

    std::atomic<bool> task_seen_{false};

    QueueHandle_t queue_ = nullptr;
    TaskHandle_t worker_ = nullptr;
    StaticQueue_t queue_storage_{};
    std::uint8_t queue_items_[kEventQueueLen * sizeof(TransportEvent)]{};
    StaticTask_t worker_storage_{};
    StackType_t worker_stack_[kWorkerStackBytes / sizeof(StackType_t)]{};
};

class EspMonotonicClock : public MonotonicClock {
  public:
    Millis monotonic_ms() const override;
};

} // namespace publisher
} // namespace kumi
