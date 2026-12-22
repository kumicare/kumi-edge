// Runs the real ESP-IDF adapter against a scripted esp-mqtt. The worker task is
// stepped by hand, so every interleaving below is deterministic.
#include "esp_mqtt_transport.hpp"
#include "fake_flash.hpp"

#include <cassert>
#include <climits>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

struct FakeClient {
    esp_mqtt_client_config_t config{};
    esp_event_handler_t handler = nullptr;
    void *arg = nullptr;
    esp_mqtt_client_connection_state_t state = MQTT_CLIENT_STATE_NOT_STARTED;
    bool destroyed = false;
    struct Sent {
        std::string topic, payload;
        int qos, retain;
        bool store;
    };
    std::vector<Sent> sent;
    esp_mqtt_error_codes_t errors{};
    int reason_code = 0; // shared by all events, like the real client

    void emit(esp_mqtt_event_id_t id, int msg_id = 0) {
        assert(!destroyed);
        esp_mqtt_event_t event{this, msg_id, &errors, reason_code};
        handler(arg, "MQTT_EVENTS", id, &event);
    }
    void connect() {
        emit(MQTT_EVENT_BEFORE_CONNECT);
        state = MQTT_CLIENT_STATE_CONNECTED;
        emit(MQTT_EVENT_CONNECTED);
    }
    void abort() {
        state = MQTT_CLIENT_STATE_WAITING_RECONNECT;
        emit(MQTT_EVENT_DISCONNECTED);
    }
};

namespace {

struct WorkerIdle {};
void (*worker_function)(void *) = nullptr;
void *worker_argument = nullptr;
int notifications = 0;
int delays = 0;
bool fail_init = false;
bool fail_start = false;
bool task_dies_early = false;
std::vector<std::unique_ptr<FakeClient>> clients;

void run_worker() {
    try {
        worker_function(worker_argument);
    } catch (const WorkerIdle &) {
    }
}

FakeClient &newest() { return *clients.back(); }

int live_clients() {
    int live = 0;
    for (const auto &client : clients)
        live += client->destroyed ? 0 : 1;
    return live;
}

} // namespace

esp_err_t esp_crt_bundle_attach(void *) { return ESP_OK; }
std::int64_t esp_timer_get_time() { return 5999; }
void portENTER_CRITICAL(portMUX_TYPE *lock) {
    assert(!lock->held);
    lock->held = true;
}
void portEXIT_CRITICAL(portMUX_TYPE *lock) {
    assert(lock->held);
    lock->held = false;
}
QueueHandle_t xQueueCreateStatic(UBaseType_t length, UBaseType_t size, std::uint8_t *items,
                                 StaticQueue_t *queue) {
    *queue = {items, size, length, 0};
    return queue;
}
BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t wait) {
    assert(wait == 0); // callbacks must not block
    if (queue->count == queue->capacity)
        return 0;
    std::memcpy(queue->items + queue->count++ * queue->item_size, item, queue->item_size);
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t queue, void *item, TickType_t wait) {
    assert(wait == 0); // the owner task must not block
    if (queue->count == 0)
        return 0;
    std::memcpy(item, queue->items, queue->item_size);
    --queue->count;
    std::memmove(queue->items, queue->items + queue->item_size, queue->count * queue->item_size);
    return pdTRUE;
}
TaskHandle_t xTaskCreateStatic(void (*function)(void *), const char *, std::uint32_t, void *arg,
                               UBaseType_t, StackType_t *, StaticTask_t *task) {
    worker_function = function;
    worker_argument = arg;
    return task;
}
void xTaskNotifyGive(TaskHandle_t) { ++notifications; }
std::uint32_t ulTaskNotifyTake(BaseType_t, TickType_t) {
    if (notifications == 0)
        throw WorkerIdle{};
    notifications = 0;
    return 1;
}
void vTaskDelay(TickType_t) {
    // The client task gets its first time slice only after a few polls.
    if (++delays == 3 && !newest().destroyed)
        newest().emit(MQTT_EVENT_BEFORE_CONNECT);
    assert(delays < 100);
}
esp_mqtt_client_handle_t esp_mqtt_client_init(const esp_mqtt_client_config_t *config) {
    if (fail_init)
        return nullptr;
    clients.push_back(std::make_unique<FakeClient>());
    newest().config = *config;
    return clients.back().get();
}
esp_err_t esp_mqtt_client_register_event(esp_mqtt_client_handle_t client, esp_mqtt_event_id_t id,
                                         esp_event_handler_t handler, void *arg) {
    assert(id == MQTT_EVENT_ANY);
    client->handler = handler;
    client->arg = arg;
    return ESP_OK;
}
esp_err_t esp_mqtt_client_start(esp_mqtt_client_handle_t client) {
    if (fail_start)
        return ESP_FAIL;
    if (!task_dies_early)
        client->state = MQTT_CLIENT_STATE_CONNECTING;
    return ESP_OK;
}
esp_err_t esp_mqtt_client_destroy(esp_mqtt_client_handle_t client) {
    assert(!client->destroyed);
    client->destroyed = true;
    return ESP_OK;
}
int esp_mqtt_client_enqueue(esp_mqtt_client_handle_t client, const char *topic, const char *data,
                            int len, int qos, int retain, bool store) {
    assert(!client->destroyed);
    assert(len > 0);
    client->sent.push_back({topic, std::string(data, data + len), qos, retain, store});
    return 40 + static_cast<int>(client->sent.size());
}
esp_mqtt_client_connection_state_t esp_mqtt_client_get_state(esp_mqtt_client_handle_t client) {
    return client->state;
}

namespace {

using namespace kumi::publisher;

constexpr char kCa[] = "-----BEGIN CERTIFICATE-----\nSYNTHETIC-CA\n";
const std::uint8_t kPayload[] = {'d', 'a', 't', 'a'};

BrokerConfig broker_config() {
    BrokerConfig config;
    config.host = "broker.test";
    config.client_id = "kumi-gw-a";
    config.username = "synthetic-user";
    config.password = "synthetic-password";
    config.ca_pem = kCa;
    config.client_cert_pem = "";
    config.client_key_pem = "";
    return config;
}

struct Rig {
    Rig() {
        clients.clear();
        notifications = delays = 0;
        fail_init = fail_start = task_dies_early = false;
        assert(transport.begin());
        assert(transport.begin());
    }
    Attempt connect(BrokerConfig config = broker_config()) {
        const Attempt attempt = transport.begin_connect(config);
        run_worker();
        return attempt;
    }
    TransportEvent next() {
        TransportEvent event;
        assert(transport.poll_event(&event));
        return event;
    }
    bool idle() {
        TransportEvent event;
        return !transport.poll_event(&event);
    }
    EspMqttTransport transport;
};

void test_client_configuration() {
    Rig rig;
    rig.connect();
    const auto &config = newest().config;
    assert(std::string(config.broker.address.hostname) == "broker.test");
    assert(config.broker.address.uri == nullptr);
    assert(config.broker.address.port == 8883);
    assert(config.broker.address.transport == MQTT_TRANSPORT_OVER_SSL);
    assert(config.broker.verification.certificate == kCa);
    assert(config.broker.verification.crt_bundle_attach == nullptr);
    assert(!config.broker.verification.skip_cert_common_name_check);
    assert(config.broker.verification.common_name == nullptr);
    assert(!config.broker.verification.use_global_ca_store);
    assert(std::string(config.credentials.client_id) == "kumi-gw-a");
    assert(config.credentials.authentication.certificate == nullptr);
    assert(config.credentials.authentication.key == nullptr);
    assert(config.session.protocol_ver == MQTT_PROTOCOL_V_5);
    assert(!config.session.disable_clean_session);
    assert(config.session.message_retransmit_timeout == INT_MAX);
    assert(config.network.disable_auto_reconnect);
    assert(config.outbox.limit == kMaxPublishPacketLen);

    auto bundle = broker_config();
    bundle.ca_pem = "";
    bundle.use_certificate_bundle = true;
    newest().connect();
    rig.connect(bundle);
    assert(newest().config.broker.verification.crt_bundle_attach == esp_crt_bundle_attach);
    assert(newest().config.broker.verification.certificate == nullptr);
}

void test_publish_is_qos1_not_retained_and_copied() {
    Rig rig;
    assert(rig.transport.publish("t", kPayload, sizeof(kPayload)) <= 0);
    rig.connect();
    newest().connect();
    std::uint8_t payload[] = {'a', 0, 'b'};
    const PacketId id = rig.transport.publish("topic", payload, sizeof(payload));
    assert(id == 41);
    payload[0] = 'z';
    const auto &sent = newest().sent.at(0);
    assert(sent.topic == "topic");
    assert(sent.payload == std::string("a\0b", 3));
    assert(sent.qos == 1 && sent.retain == 0 && sent.store);

    assert(rig.transport.publish("topic", payload, 0) <= 0);
    assert(rig.transport.publish("topic", nullptr, 1) <= 0);
    assert(newest().sent.size() == 1);
    rig.transport.disconnect();
    assert(rig.transport.publish("topic", payload, sizeof(payload)) <= 0);
}

void test_puback_reason_codes_are_forwarded() {
    Rig rig;
    const Attempt attempt = rig.connect();
    newest().connect();
    assert(rig.next().kind == EventKind::Connected);
    // Bytes pass through unchanged. Anything else, even if its low byte looks like
    // success (0x100, 0x110), becomes a failure.
    for (int raw = -0x200; raw <= 0x200; ++raw) {
        const int expected = raw >= 0 && raw <= 0xFF ? raw : 0x81;
        newest().reason_code = raw;
        newest().emit(MQTT_EVENT_PUBLISHED, 41);
        const auto event = rig.next();
        assert(event.kind == EventKind::Puback);
        assert(event.attempt == attempt);
        assert(event.packet_id == 41);
        assert(event.reason_code == expected);
    }
}

void test_disconnect_reason_is_not_stale() {
    Rig rig;
    rig.connect();
    newest().connect();
    rig.next();
    newest().reason_code = 0x87; // left over from an earlier PUBACK
    newest().abort();
    auto event = rig.next();
    assert(event.kind == EventKind::Disconnected && event.reason_code == 0);

    rig.connect();
    newest().connect();
    rig.next();
    newest().reason_code = 0x8E;
    newest().emit(MQTT_EVENT_DISCONNECTED); // DISCONNECT packet, link still open
    event = rig.next();
    assert(event.kind == EventKind::Disconnected && event.reason_code == 0x8E);
}

void test_error_classification() {
    Rig rig;
    rig.connect();
    newest().emit(MQTT_EVENT_BEFORE_CONNECT);
    const struct {
        esp_mqtt_error_codes_t error;
        EventKind kind;
        int reason;
    } cases[] = {
        // A failed handshake reports no usable certificate flags, only the mbedTLS code.
        {{ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED, 0x2700, 0, MQTT_ERROR_TYPE_TCP_TRANSPORT, 0},
         EventKind::CertificateRejected,
         0},
        {{ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED, 0x3000, 0, MQTT_ERROR_TYPE_TCP_TRANSPORT, 0},
         EventKind::CertificateRejected,
         0},
        {{ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED, 0x7A00, 0, MQTT_ERROR_TYPE_TCP_TRANSPORT, 0},
         EventKind::CertificateRejected,
         0},
        // -1 is mbedTLS for "no verification result".
        {{ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED, 0x7280, -1, MQTT_ERROR_TYPE_TCP_TRANSPORT, 0},
         EventKind::TlsFailed,
         0},
        {{ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED, 0x7780, 0, MQTT_ERROR_TYPE_TCP_TRANSPORT, 0},
         EventKind::TlsFailed,
         0},
        {{ESP_ERR_ESP_TLS_SERVER_HANDSHAKE_TIMEOUT, 0, 0, MQTT_ERROR_TYPE_TCP_TRANSPORT, 0},
         EventKind::TlsFailed,
         0},
        {{ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME, 0, 0, MQTT_ERROR_TYPE_TCP_TRANSPORT, 0},
         EventKind::NetworkFailed,
         0},
        {{ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT, 0, 0, MQTT_ERROR_TYPE_TCP_TRANSPORT, 0},
         EventKind::NetworkFailed,
         0},
        {{0, 0, 0, MQTT_ERROR_TYPE_TCP_TRANSPORT, 0}, EventKind::NetworkFailed, 0},
        {{0, 0, 0, MQTT_ERROR_TYPE_CONNECTION_REFUSED, 0x87}, EventKind::ConnectRefused, 0x87},
    };
    for (const auto &c : cases) {
        newest().errors = c.error;
        newest().emit(MQTT_EVENT_ERROR);
        const auto event = rig.next();
        assert(event.kind == c.kind);
        assert(event.reason_code == c.reason);
    }
}

void test_one_client_at_a_time_and_newest_wins() {
    Rig rig;
    const Attempt first = rig.connect();
    newest().connect();
    assert(rig.next().attempt == first);

    // The owner changes its mind several times before the worker runs.
    rig.transport.disconnect();
    rig.transport.begin_connect(broker_config());
    rig.transport.disconnect();
    const Attempt last = rig.transport.begin_connect(broker_config());
    newest().emit(MQTT_EVENT_PUBLISHED, 41); // late event from the first client
    run_worker();
    assert(clients.size() == 2);
    assert(live_clients() == 1);
    assert(rig.next().attempt == first);
    newest().connect();
    assert(rig.next().attempt == last);

    rig.transport.disconnect();
    run_worker();
    assert(live_clients() == 0);
    rig.transport.disconnect();
    run_worker();
    assert(clients.size() == 2);
}

void test_destroy_waits_for_client_task() {
    Rig rig;
    rig.connect();
    rig.transport.disconnect();
    run_worker(); // no event seen yet: the third poll delivers BEFORE_CONNECT
    assert(delays == 3);
    assert(live_clients() == 0);

    Rig dead;
    task_dies_early = true;
    dead.connect();
    dead.transport.disconnect();
    run_worker();
    assert(delays == 1);
    assert(live_clients() == 0);
}

void test_client_creation_failure_is_reported_once() {
    for (bool *failure : {&fail_init, &fail_start}) {
        Rig rig;
        *failure = true;
        const Attempt attempt = rig.connect();
        const auto event = rig.next();
        assert(event.attempt == attempt && event.kind == EventKind::NetworkFailed);
        assert(live_clients() == 0);
        *failure = false;
        ++notifications;
        run_worker(); // retrying is the state machine's decision
        assert(live_clients() == 0);
        rig.connect();
        assert(live_clients() == 1);
    }
}

void test_lost_event_restarts_connection() {
    Rig rig;
    const Attempt attempt = rig.connect();
    newest().connect();
    for (int i = 0; i < 9; ++i)
        newest().emit(MQTT_EVENT_PUBLISHED, i);
    for (int i = 0; i < 8; ++i)
        rig.next();
    const auto event = rig.next();
    assert(event.kind == EventKind::Disconnected && event.attempt == attempt);
    assert(rig.idle());
}

void test_lost_event_belongs_to_its_attempt() {
    Rig rig;
    const Attempt first = rig.connect();
    newest().connect();
    for (int i = 0; i < 9; ++i)
        newest().emit(MQTT_EVENT_PUBLISHED, i);
    // The owner moves on before draining. The new attempt has not failed.
    const Attempt second = rig.connect();
    for (int i = 0; i < 8; ++i)
        assert(rig.next().attempt == first);
    auto event = rig.next();
    assert(event.kind == EventKind::Disconnected && event.attempt == first);
    assert(rig.idle());
    newest().connect();
    event = rig.next();
    assert(event.kind == EventKind::Connected && event.attempt == second);

    // An unread loss of the old attempt must not hide a loss of the new one.
    for (int i = 0; i < 9; ++i)
        newest().emit(MQTT_EVENT_PUBLISHED, i);
    const Attempt third = rig.connect();
    newest().connect(); // the queue is still full, so this event is lost too
    for (int i = 0; i < 8; ++i)
        assert(rig.next().attempt == second);
    event = rig.next();
    assert(event.kind == EventKind::Disconnected && event.attempt == third);
    assert(rig.idle());
}

// Publisher, Outbox and adapter together: a PUBLISHED event with a failure
// reason must leave the record pending.
void test_denied_puback_end_to_end() {
    Rig rig;
    kumi::FakeFlash flash{64 * 1024};
    kumi::Outbox::Config outbox_config;
    outbox_config.capacity = outbox_config.acked_history = 4;
    kumi::Outbox outbox(flash, outbox_config);
    assert(outbox.open() == kumi::OutboxStatus::Ok);
    const std::uint8_t id[] = {'o', 'b', 's'};
    assert(outbox.enqueue(id, sizeof(id), kPayload, sizeof(kPayload)) == kumi::OutboxStatus::Ok);
    struct : MonotonicClock {
        Millis now = 0;
        Millis monotonic_ms() const override { return now; }
    } clock;
    Publisher publisher(outbox, rig.transport, clock, broker_config(), {"h", "g", "d"});

    const int reasons[] = {0x87, 0};
    for (const int reason : reasons) {
        publisher.tick(true);
        run_worker();
        newest().connect();
        publisher.tick(true);
        assert(newest().sent.size() == 1);
        assert(newest().sent[0].topic == "care/observation/v1/home/h/gateway/g/device/d");
        assert(newest().sent[0].payload == "data");
        newest().reason_code = reason;
        newest().emit(MQTT_EVENT_PUBLISHED, 41);
        publisher.tick(true);
        assert(outbox.pending_count() == (reason ? 1u : 0u));
        run_worker();
        clock.now += 60000;
    }
    assert(publisher.health().acked == 1);
    assert(publisher.health().rejected == 1);
}

} // namespace

int main() {
    test_client_configuration();
    test_publish_is_qos1_not_retained_and_copied();
    test_puback_reason_codes_are_forwarded();
    test_disconnect_reason_is_not_stale();
    test_error_classification();
    test_one_client_at_a_time_and_newest_wins();
    test_destroy_waits_for_client_task();
    test_client_creation_failure_is_reported_once();
    test_lost_event_restarts_connection();
    test_lost_event_belongs_to_its_attempt();
    test_denied_puback_end_to_end();
    assert(EspMonotonicClock().monotonic_ms() == 5);
    std::puts("esp transport tests passed");
}
