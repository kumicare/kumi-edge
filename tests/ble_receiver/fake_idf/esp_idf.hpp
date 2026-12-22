#pragma once
// Host stand-ins for the ESP-IDF 6.1.1 calls that the receiver makes. Only names and
// values it uses. The idf_app build checks the real headers.
#include <cstddef>
#include <cstdint>

#define CONFIG_BT_NIMBLE_ROLE_OBSERVER 1

using esp_err_t = int;
constexpr esp_err_t ESP_OK = 0;
constexpr esp_err_t ESP_FAIL = -1;
constexpr esp_err_t ESP_ERR_NO_MEM = 0x101;
std::int64_t esp_timer_get_time();

// FreeRTOS
using BaseType_t = int;
using UBaseType_t = unsigned;
using TickType_t = std::uint32_t;
struct StaticQueue_t {};
struct portMUX_TYPE {
    bool held;
};
using QueueHandle_t = StaticQueue_t *;
constexpr BaseType_t pdTRUE = 1;
constexpr BaseType_t pdFALSE = 0;
#define portMUX_INITIALIZER_UNLOCKED {false}
#define pdMS_TO_TICKS(ms) ((ms) / 10) // the default tick is 10 ms
void portENTER_CRITICAL(portMUX_TYPE *);
void portEXIT_CRITICAL(portMUX_TYPE *);
QueueHandle_t xQueueCreateStatic(UBaseType_t, UBaseType_t, std::uint8_t *, StaticQueue_t *);
BaseType_t xQueueSend(QueueHandle_t, const void *, TickType_t);
BaseType_t xQueueReceive(QueueHandle_t, void *, TickType_t);

// NimBLE port layer
using ble_npl_time_t = std::uint32_t;
enum ble_npl_error_t { BLE_NPL_OK = 0, BLE_NPL_ERROR = 255 };
struct ble_npl_event {
    void *arg;
};
struct ble_npl_eventq {};
struct ble_npl_callout {};
using ble_npl_event_fn = void(ble_npl_event *);
void *ble_npl_event_get_arg(ble_npl_event *);
int ble_npl_callout_init(ble_npl_callout *, ble_npl_eventq *, ble_npl_event_fn *, void *);
ble_npl_error_t ble_npl_callout_reset(ble_npl_callout *, ble_npl_time_t);
ble_npl_time_t ble_npl_time_ms_to_ticks32(std::uint32_t);
esp_err_t nimble_port_init();
ble_npl_eventq *nimble_port_get_dflt_eventq();
void nimble_port_run();
void nimble_port_freertos_deinit();
esp_err_t esp_nimble_enable(void *);

// NimBLE host
constexpr std::int32_t BLE_HS_FOREVER = INT32_MAX;
constexpr int BLE_HS_EALREADY = 2;
constexpr int BLE_HS_ETIMEOUT_HCI = 19;
enum { BLE_OWN_ADDR_PUBLIC };
enum { BLE_GAP_EVENT_DISC = 7, BLE_GAP_EVENT_DISC_COMPLETE = 8 };
struct ble_hs_cfg_t {
    void (*sync_cb)();
    void (*reset_cb)(int);
};
extern ble_hs_cfg_t ble_hs_cfg;
struct ble_gap_disc_params {
    std::uint16_t itvl, window;
    std::uint8_t filter_policy;
    std::uint8_t limited : 1, passive : 1, filter_duplicates : 1, disable_observer_mode : 1;
};
struct ble_gap_event {
    std::uint8_t type;
    struct {
        std::uint8_t length_data;
        std::int8_t rssi;
        const std::uint8_t *data;
    } disc;
};
using ble_gap_event_fn = int(ble_gap_event *, void *);
int ble_gap_disc(std::uint8_t, std::int32_t, const ble_gap_disc_params *, ble_gap_event_fn *,
                 void *);
int ble_gap_disc_active();
int ble_hs_synced();
