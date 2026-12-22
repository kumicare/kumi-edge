#pragma once
// Host stand-ins for the ESP-IDF 6.1.1 calls that the adapters make. Only names and
// values the adapters use. The idf_app build checks the real headers.
#include <sys/time.h>

#include <cstddef>
#include <cstdint>

#define CONFIG_LWIP_IPV4 1

using esp_err_t = int;
constexpr esp_err_t ESP_OK = 0;
constexpr esp_err_t ESP_FAIL = -1;
constexpr esp_err_t ESP_ERR_NO_MEM = 0x101;
constexpr esp_err_t ESP_ERR_INVALID_STATE = 0x103;
constexpr esp_err_t ESP_ERR_TIMEOUT = 0x107;
constexpr esp_err_t ESP_ERR_WIFI_SSID = 0x300A;
constexpr esp_err_t ESP_ERR_WIFI_PASSWORD = 0x300B;
constexpr esp_err_t ESP_ERR_WIFI_NOT_CONNECT = 0x300F;

// FreeRTOS
using BaseType_t = int;
using UBaseType_t = unsigned;
using TickType_t = std::uint32_t;
using StackType_t = std::uint8_t;
struct StaticTask_t {};
struct portMUX_TYPE {
    bool held;
};
using TaskHandle_t = StaticTask_t *;
constexpr BaseType_t pdTRUE = 1;
#define portMUX_INITIALIZER_UNLOCKED {false}
#define pdMS_TO_TICKS(ms) (ms)
void portENTER_CRITICAL(portMUX_TYPE *);
void portEXIT_CRITICAL(portMUX_TYPE *);
TaskHandle_t xTaskCreateStatic(void (*)(void *), const char *, std::uint32_t, void *, UBaseType_t,
                               StackType_t *, StaticTask_t *);
void xTaskNotifyGive(TaskHandle_t);
std::uint32_t ulTaskNotifyTake(BaseType_t, TickType_t);
void vTaskDelay(TickType_t);

// Log, timer, wall clock
enum esp_log_level_t { ESP_LOG_NONE, ESP_LOG_ERROR, ESP_LOG_WARN, ESP_LOG_INFO };
void esp_log_level_set(const char *, esp_log_level_t);
esp_log_level_t esp_log_level_get(const char *);
std::int64_t esp_timer_get_time();
int fake_gettimeofday(timeval *, void *);
#define gettimeofday fake_gettimeofday

// Events
using esp_event_base_t = const char *;
using esp_event_handler_t = void (*)(void *, esp_event_base_t, std::int32_t, void *);
using esp_event_handler_instance_t = void *;
#define ESP_EVENT_DEFINE_BASE(name) const esp_event_base_t name = #name
extern const esp_event_base_t WIFI_EVENT;
extern const esp_event_base_t IP_EVENT;
esp_err_t esp_event_loop_create_default();
esp_err_t esp_event_handler_instance_register(esp_event_base_t, std::int32_t, esp_event_handler_t,
                                              void *, esp_event_handler_instance_t *);
esp_err_t esp_event_post(esp_event_base_t, std::int32_t, const void *, std::size_t, TickType_t);

// Network interface
struct esp_netif_t {};
struct esp_netif_config_t {};
#define ESP_NETIF_DEFAULT_WIFI_STA()                                                               \
    {}
struct esp_ip4_addr_t {
    std::uint32_t addr;
};
struct esp_netif_ip_info_t {
    esp_ip4_addr_t ip, netmask, gw;
};
struct ip_event_got_ip_t {
    esp_netif_t *esp_netif;
    esp_netif_ip_info_t ip_info;
    bool ip_changed;
};
enum { IP_EVENT_STA_GOT_IP, IP_EVENT_STA_LOST_IP };
esp_err_t esp_netif_init();
esp_netif_t *esp_netif_new(const esp_netif_config_t *);
esp_err_t esp_netif_attach_wifi_station(esp_netif_t *);
void esp_netif_destroy_default_wifi(void *);
void esp_netif_action_stop(void *, esp_event_base_t, std::int32_t, void *);
esp_err_t esp_netif_get_ip_info(esp_netif_t *, esp_netif_ip_info_t *);

// Wi-Fi
enum {
    WIFI_EVENT_STA_START = 2,
    WIFI_EVENT_STA_STOP,
    WIFI_EVENT_STA_CONNECTED,
    WIFI_EVENT_STA_DISCONNECTED
};
enum {
    WIFI_REASON_ASSOC_LEAVE = 8,
    WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT = 15,
    WIFI_REASON_BEACON_TIMEOUT = 200,
    WIFI_REASON_NO_AP_FOUND = 201,
    WIFI_REASON_AUTH_FAIL = 202,
    WIFI_REASON_HANDSHAKE_TIMEOUT = 204
};
enum wifi_auth_mode_t { WIFI_AUTH_OPEN, WIFI_AUTH_WEP, WIFI_AUTH_WPA_PSK, WIFI_AUTH_WPA2_PSK };
enum wifi_sae_pwe_method_t { WPA3_SAE_PWE_UNSPECIFIED, WPA3_SAE_PWE_BOTH = 3 };
enum wifi_storage_t { WIFI_STORAGE_FLASH, WIFI_STORAGE_RAM };
enum wifi_mode_t { WIFI_MODE_NULL, WIFI_MODE_STA };
enum wifi_interface_t { WIFI_IF_STA };
struct wifi_event_sta_disconnected_t {
    std::uint8_t ssid[32], ssid_len, bssid[6], reason;
};
struct wifi_ap_record_t {
    std::uint8_t ssid[33];
};
struct wifi_init_config_t {
    int nvs_enable;
};
#define WIFI_INIT_CONFIG_DEFAULT() {1}
union wifi_config_t {
    struct {
        std::uint8_t ssid[32], password[64];
        struct {
            wifi_auth_mode_t authmode;
        } threshold;
        wifi_sae_pwe_method_t sae_pwe_h2e;
    } sta;
};
esp_err_t esp_wifi_set_default_wifi_sta_handlers();
esp_err_t esp_wifi_init(const wifi_init_config_t *);
esp_err_t esp_wifi_set_storage(wifi_storage_t);
esp_err_t esp_wifi_set_mode(wifi_mode_t);
esp_err_t esp_wifi_set_config(wifi_interface_t, wifi_config_t *);
esp_err_t esp_wifi_start();
esp_err_t esp_wifi_stop();
esp_err_t esp_wifi_connect();
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *);

// SNTP
using esp_sntp_time_cb_t = void (*)(timeval *);
struct esp_sntp_config_t {
    bool smooth_sync, wait_for_sync, start;
    esp_sntp_time_cb_t sync_cb;
    const char *servers[1];
};
#define ESP_NETIF_SNTP_DEFAULT_CONFIG(server)                                                      \
    {                                                                                              \
        false, true, true, nullptr, { server }                                                     \
    }
esp_err_t esp_netif_sntp_init(const esp_sntp_config_t *);
void esp_netif_sntp_deinit();
void esp_sntp_stop();
bool esp_sntp_enabled();
