#pragma once
// Host stand-ins for the ESP-IDF and esp-mqtt 1.2.0 calls that the adapter makes.
// Only names and values the adapter uses. The idf_app build checks the real headers.
#include <cstddef>
#include <cstdint>

#define CONFIG_MQTT_PROTOCOL_5 1
#define CONFIG_MQTT_TRANSPORT_SSL 1
#define CONFIG_MBEDTLS_CERTIFICATE_BUNDLE 1
#define MBEDTLS_ERR_X509_CERT_VERIFY_FAILED -0x2700
#define MBEDTLS_ERR_X509_FATAL_ERROR -0x3000
#define MBEDTLS_ERR_SSL_BAD_CERTIFICATE -0x7A00

using esp_err_t = int;
using esp_event_base_t = const char *;
using esp_event_handler_t = void (*)(void *, esp_event_base_t, std::int32_t, void *);
constexpr esp_err_t ESP_OK = 0;
constexpr esp_err_t ESP_FAIL = -1;
constexpr esp_err_t ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME = 0x8001;
constexpr esp_err_t ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST = 0x8004;
constexpr esp_err_t ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT = 0x8006;
constexpr esp_err_t ESP_ERR_ESP_TLS_SERVER_HANDSHAKE_TIMEOUT = 0x8009;
constexpr esp_err_t ESP_ERR_MBEDTLS_CERT_PARTLY_OK = 0x8010;
constexpr esp_err_t ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED = 0x801A;

esp_err_t esp_crt_bundle_attach(void *);
std::int64_t esp_timer_get_time();

using BaseType_t = int;
using UBaseType_t = unsigned;
using TickType_t = std::uint32_t;
using StackType_t = std::uint8_t;
struct StaticQueue_t {
    std::uint8_t *items;
    std::size_t item_size, capacity, count;
};
struct StaticTask_t {};
struct portMUX_TYPE {
    bool held;
};
using QueueHandle_t = StaticQueue_t *;
using TaskHandle_t = StaticTask_t *;
constexpr BaseType_t pdTRUE = 1;
constexpr TickType_t portMAX_DELAY = 0xFFFFFFFF;
#define portMUX_INITIALIZER_UNLOCKED {false}
#define pdMS_TO_TICKS(ms) (ms)
void portENTER_CRITICAL(portMUX_TYPE *);
void portEXIT_CRITICAL(portMUX_TYPE *);
QueueHandle_t xQueueCreateStatic(UBaseType_t, UBaseType_t, std::uint8_t *, StaticQueue_t *);
BaseType_t xQueueSend(QueueHandle_t, const void *, TickType_t);
BaseType_t xQueueReceive(QueueHandle_t, void *, TickType_t);
TaskHandle_t xTaskCreateStatic(void (*)(void *), const char *, std::uint32_t, void *, UBaseType_t,
                               StackType_t *, StaticTask_t *);
void xTaskNotifyGive(TaskHandle_t);
std::uint32_t ulTaskNotifyTake(BaseType_t, TickType_t);
void vTaskDelay(TickType_t);

enum esp_mqtt_event_id_t {
    MQTT_EVENT_ANY = -1,
    MQTT_EVENT_ERROR = 0,
    MQTT_EVENT_CONNECTED,
    MQTT_EVENT_DISCONNECTED,
    MQTT_EVENT_SUBSCRIBED,
    MQTT_EVENT_UNSUBSCRIBED,
    MQTT_EVENT_PUBLISHED,
    MQTT_EVENT_DATA,
    MQTT_EVENT_BEFORE_CONNECT,
};
enum esp_mqtt_error_type_t {
    MQTT_ERROR_TYPE_NONE = 0,
    MQTT_ERROR_TYPE_TCP_TRANSPORT,
    MQTT_ERROR_TYPE_CONNECTION_REFUSED,
};
enum esp_mqtt_transport_t {
    MQTT_TRANSPORT_UNKNOWN,
    MQTT_TRANSPORT_OVER_TCP,
    MQTT_TRANSPORT_OVER_SSL
};
enum esp_mqtt_protocol_ver_t {
    MQTT_PROTOCOL_UNDEFINED,
    MQTT_PROTOCOL_V_3_1_1 = 2,
    MQTT_PROTOCOL_V_5
};
enum esp_mqtt_client_connection_state_t {
    MQTT_CLIENT_STATE_NOT_STARTED = 1,
    MQTT_CLIENT_STATE_CONNECTED = 3,
    MQTT_CLIENT_STATE_WAITING_RECONNECT,
    MQTT_CLIENT_STATE_CONNECTING,
};
struct esp_mqtt_error_codes_t {
    esp_err_t esp_tls_last_esp_err;
    int esp_tls_stack_err;
    int esp_tls_cert_verify_flags;
    esp_mqtt_error_type_t error_type;
    int connect_return_code;
};
struct FakeClient;
using esp_mqtt_client_handle_t = FakeClient *;
struct esp_mqtt_event_t {
    esp_mqtt_client_handle_t client;
    int msg_id;
    esp_mqtt_error_codes_t *error_handle;
    int reason_code;
};
struct esp_mqtt_client_config_t {
    struct {
        struct {
            const char *uri, *hostname;
            esp_mqtt_transport_t transport;
            std::uint32_t port;
        } address;
        struct {
            bool use_global_ca_store;
            esp_err_t (*crt_bundle_attach)(void *);
            const char *certificate;
            bool skip_cert_common_name_check;
            const char *common_name;
        } verification;
    } broker;
    struct {
        const char *username, *client_id;
        struct {
            const char *password, *certificate, *key;
        } authentication;
    } credentials;
    struct {
        bool disable_clean_session;
        int keepalive;
        esp_mqtt_protocol_ver_t protocol_ver;
        int message_retransmit_timeout;
    } session;
    struct {
        int timeout_ms;
        bool disable_auto_reconnect;
    } network;
    struct {
        std::uint64_t limit;
    } outbox;
};
esp_mqtt_client_handle_t esp_mqtt_client_init(const esp_mqtt_client_config_t *);
esp_err_t esp_mqtt_client_start(esp_mqtt_client_handle_t);
esp_err_t esp_mqtt_client_destroy(esp_mqtt_client_handle_t);
esp_err_t esp_mqtt_client_register_event(esp_mqtt_client_handle_t, esp_mqtt_event_id_t,
                                         esp_event_handler_t, void *);
int esp_mqtt_client_enqueue(esp_mqtt_client_handle_t, const char *, const char *, int, int, int,
                            bool);
esp_mqtt_client_connection_state_t esp_mqtt_client_get_state(esp_mqtt_client_handle_t);
