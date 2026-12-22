#include "esp_mqtt_transport.hpp"

#include "esp_timer.h"
#include "esp_tls_errors.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509.h"
#include "sdkconfig.h"
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif

#include <climits>

#if !CONFIG_MQTT_PROTOCOL_5
#error "MQTT 5 is required: MQTT 3.1.1 cannot report a denied publish"
#endif
#if !CONFIG_MQTT_TRANSPORT_SSL
#error "The publisher only speaks MQTT over TLS"
#endif
#if CONFIG_ESP_TLS_SKIP_SERVER_CERT_VERIFY
#error "Server certificate verification must stay on"
#endif
#if CONFIG_MQTT_DISABLE_API_LOCKS
#error "The worker relies on esp-mqtt API locks for a safe start and stop"
#endif

namespace kumi {
namespace publisher {
namespace {

constexpr std::uint8_t kMalformedPacket = 0x81;
constexpr int kNetworkTimeoutMs = 10000;
constexpr int kKeepaliveSeconds = 60;

const char *or_null(const char *text) { return text && *text ? text : nullptr; }

// esp-mqtt stores -1 when it cannot parse a reason code. Never read that as success.
std::uint8_t reason_byte(int reason) {
    return reason >= 0 && reason <= 0xFF ? static_cast<std::uint8_t>(reason) : kMalformedPacket;
}

EventKind classify(const esp_mqtt_error_codes_t &error) {
    if (error.error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED)
        return EventKind::ConnectRefused;
    // esp_tls_cert_verify_flags is useless here: mbedTLS has no session yet when
    // a handshake fails. The certificate bundle reports a wrong hostname as FATAL_ERROR.
    if (error.esp_tls_stack_err == -MBEDTLS_ERR_X509_CERT_VERIFY_FAILED ||
        error.esp_tls_stack_err == -MBEDTLS_ERR_X509_FATAL_ERROR ||
        error.esp_tls_stack_err == -MBEDTLS_ERR_SSL_BAD_CERTIFICATE)
        return EventKind::CertificateRejected;
    // Codes below CERT_PARTLY_OK are DNS, socket and connect errors.
    if (error.esp_tls_last_esp_err == ESP_ERR_ESP_TLS_SERVER_HANDSHAKE_TIMEOUT ||
        error.esp_tls_last_esp_err >= ESP_ERR_MBEDTLS_CERT_PARTLY_OK)
        return EventKind::TlsFailed;
    return EventKind::NetworkFailed;
}

} // namespace

bool EspMqttTransport::begin() {
    if (worker_)
        return true;
    queue_ =
        xQueueCreateStatic(kEventQueueLen, sizeof(TransportEvent), queue_items_, &queue_storage_);
    if (!queue_)
        return false;
    worker_ = xTaskCreateStatic(worker_entry, "kumi_mqtt", kWorkerStackBytes, this, kWorkerPriority,
                                worker_stack_, &worker_storage_);
    return worker_ != nullptr;
}

void EspMqttTransport::want(Attempt attempt, const BrokerConfig *config) {
    portENTER_CRITICAL(&lock_);
    wanted_ = attempt;
    if (config)
        config_ = *config;
    publishable_ = nullptr;
    portEXIT_CRITICAL(&lock_);
    if (worker_)
        xTaskNotifyGive(worker_);
}

void EspMqttTransport::start_connect(Attempt attempt, const BrokerConfig &config) {
    want(attempt, &config);
}

void EspMqttTransport::disconnect() { want(0, nullptr); }

PacketId EspMqttTransport::publish(const char *topic, const std::uint8_t *payload,
                                   std::size_t payload_len) {
    // esp-mqtt calls strlen() on the data when the length is 0.
    if (!payload || payload_len == 0 || payload_len > Outbox::kMaxPayloadLen)
        return -1;
    portENTER_CRITICAL(&lock_);
    const esp_mqtt_client_handle_t client = publishable_;
    portEXIT_CRITICAL(&lock_);
    if (!client)
        return -1;
    // The worker destroys this client only after the owner task, which is
    // running this function, withdraws it. enqueue() copies the message and
    // leaves sending to the esp-mqtt task; esp_mqtt_client_publish() would block.
    return esp_mqtt_client_enqueue(client, topic, reinterpret_cast<const char *>(payload),
                                   static_cast<int>(payload_len), /*qos=*/1, /*retain=*/0,
                                   /*store=*/true);
}

bool EspMqttTransport::poll_event(TransportEvent *out) {
    if (!queue_)
        return false;
    if (xQueueReceive(queue_, out, 0) == pdTRUE)
        return true;
    portENTER_CRITICAL(&lock_);
    const Attempt attempt = lost_attempt_;
    lost_attempt_ = 0;
    portEXIT_CRITICAL(&lock_);
    if (attempt == 0)
        return false;
    // An unknown event is missing. End that attempt instead of guessing. If the
    // owner has already moved on, the Publisher ignores this as stale.
    *out = TransportEvent{attempt, EventKind::Disconnected, 0, 0};
    return true;
}

void EspMqttTransport::post(EventKind kind, PacketId packet_id, std::uint8_t reason_code) {
    const TransportEvent event{client_attempt_, kind, packet_id, reason_code};
    if (xQueueSend(queue_, &event, 0) == pdTRUE)
        return;
    portENTER_CRITICAL(&lock_);
    lost_attempt_ = event.attempt;
    portEXIT_CRITICAL(&lock_);
}

void EspMqttTransport::worker_entry(void *self) {
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        static_cast<EspMqttTransport *>(self)->reconcile();
    }
}

void EspMqttTransport::reconcile() {
    portENTER_CRITICAL(&lock_);
    Attempt wanted = wanted_;
    portEXIT_CRITICAL(&lock_);
    if (client_ && client_attempt_ != wanted)
        destroy_client();

    // destroy_client() can take seconds, so look again.
    portENTER_CRITICAL(&lock_);
    wanted = wanted_;
    const BrokerConfig config = config_;
    portEXIT_CRITICAL(&lock_);
    // A failed attempt is not repeated here; the state machine owns the backoff.
    if (client_ || wanted == 0 || wanted == client_attempt_)
        return;
    client_attempt_ = wanted;
    if (!create_client(wanted, config))
        post(EventKind::NetworkFailed);
}

bool EspMqttTransport::create_client(Attempt attempt, const BrokerConfig &config) {
    esp_mqtt_client_config_t mqtt{};
    mqtt.broker.address.hostname = config.host;
    mqtt.broker.address.port = config.port;
    mqtt.broker.address.transport = MQTT_TRANSPORT_OVER_SSL;
    mqtt.broker.verification.skip_cert_common_name_check = false;
    if (config.use_certificate_bundle) {
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
        mqtt.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
#else
        return false;
#endif
    } else {
        mqtt.broker.verification.certificate = config.ca_pem;
    }
    mqtt.credentials.client_id = config.client_id;
    mqtt.credentials.username = or_null(config.username);
    mqtt.credentials.authentication.password = or_null(config.password);
    mqtt.credentials.authentication.certificate = or_null(config.client_cert_pem);
    mqtt.credentials.authentication.key = or_null(config.client_key_pem);
    mqtt.session.protocol_ver = MQTT_PROTOCOL_V_5;
    mqtt.session.keepalive = kKeepaliveSeconds;
    // One send per attempt: no reconnect, no resend on the open connection.
    mqtt.session.message_retransmit_timeout = INT_MAX;
    mqtt.network.disable_auto_reconnect = true;
    mqtt.network.timeout_ms = kNetworkTimeoutMs;
    mqtt.outbox.limit = kMaxPublishPacketLen;

    client_ = esp_mqtt_client_init(&mqtt);
    if (!client_)
        return false;
    task_seen_.store(false);
    if (esp_mqtt_client_register_event(client_, MQTT_EVENT_ANY, on_event, this) != ESP_OK ||
        esp_mqtt_client_start(client_) != ESP_OK) {
        esp_mqtt_client_destroy(client_);
        client_ = nullptr;
        return false;
    }
    portENTER_CRITICAL(&lock_);
    if (wanted_ == attempt)
        publishable_ = client_;
    portEXIT_CRITICAL(&lock_);
    return true;
}

void EspMqttTransport::destroy_client() {
    // esp_mqtt_client_destroy() skips the stop when the client task has not run
    // yet, and would free the client under it. Wait for the task's first event,
    // or for the task to give up before sending one.
    while (!task_seen_.load()) {
        const bool ended = esp_mqtt_client_get_state(client_) == MQTT_CLIENT_STATE_NOT_STARTED;
        vTaskDelay(pdMS_TO_TICKS(ended ? 100 : 10));
        if (ended)
            break;
    }
    esp_mqtt_client_destroy(client_); // stops the task and joins it first
    client_ = nullptr;
}

// Runs in the esp-mqtt task. Must not block, and must not touch the Publisher or the Outbox.
void EspMqttTransport::on_event(void *self, esp_event_base_t, std::int32_t id, void *data) {
    auto &transport = *static_cast<EspMqttTransport *>(self);
    const auto &event = *static_cast<const esp_mqtt_event_t *>(data);
    switch (id) {
    case MQTT_EVENT_BEFORE_CONNECT:
        transport.task_seen_.store(true);
        break;
    case MQTT_EVENT_CONNECTED:
        transport.post(EventKind::Connected);
        break;
    case MQTT_EVENT_PUBLISHED:
        // Raised for every PUBACK, including one that reports a failure.
        transport.post(EventKind::Puback, event.msg_id,
                       reason_byte(static_cast<int>(event.reason_code)));
        break;
    case MQTT_EVENT_DISCONNECTED: {
        // esp-mqtt reuses one event struct. reason_code is fresh only for a
        // DISCONNECT packet, which is reported while the client still counts as
        // connected; otherwise it is left over from an earlier PUBACK.
        const bool from_broker =
            esp_mqtt_client_get_state(event.client) == MQTT_CLIENT_STATE_CONNECTED;
        transport.post(EventKind::Disconnected, 0,
                       from_broker ? reason_byte(static_cast<int>(event.reason_code)) : 0);
        break;
    }
    case MQTT_EVENT_ERROR: {
        const EventKind kind =
            event.error_handle ? classify(*event.error_handle) : EventKind::NetworkFailed;
        transport.post(kind, 0,
                       kind == EventKind::ConnectRefused
                           ? reason_byte(static_cast<int>(event.error_handle->connect_return_code))
                           : 0);
        break;
    }
    default:
        break;
    }
}

Millis EspMonotonicClock::monotonic_ms() const {
    return static_cast<Millis>(esp_timer_get_time() / 1000);
}

} // namespace publisher
} // namespace kumi
