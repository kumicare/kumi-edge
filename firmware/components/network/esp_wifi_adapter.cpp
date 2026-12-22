#include "esp_wifi_adapter.hpp"
#include "worker_wait.hpp"

#include "esp_log.h"
#include "esp_wifi.h"
#include "sdkconfig.h"

#include <algorithm>
#include <string_view>

#if CONFIG_LOG_TAG_LEVEL_IMPL_NONE
#error "Per-tag log levels are required: the Wi-Fi driver logs the SSID"
#endif
#if CONFIG_ESP_WIFI_DEBUG_PRINT
#error "Supplicant debug output can contain key material"
#endif
#if CONFIG_ESP_WIFI_ENABLE_ROAMING_APP
#error "The roaming app reconnects by itself; one attempt must be one connection"
#endif
#if !CONFIG_LWIP_IPV4
#error "The adapter reports online after an IPv4 address"
#endif

namespace kumi {
namespace network {

using connectivity::Attempt;
using connectivity::Credentials;
using connectivity::LinkObservation;
using connectivity::LinkStatus;

namespace {

ESP_EVENT_DEFINE_BASE(KUMI_NETWORK_EVENT);
constexpr std::int32_t kFence = 0;

constexpr std::uint32_t kStopEventMs = 1000;
constexpr std::uint32_t kFencePostMs = 1000;
constexpr std::uint32_t kFenceMs = 2000;

// The driver takes both values as C strings that may fill their whole array.
bool fits(std::string_view text, std::size_t capacity) {
    return text.size() <= capacity && text.find('\0') == std::string_view::npos;
}

LinkStatus connect_failure(std::uint8_t reason) {
    switch (reason) {
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT: // what a wrong WPA2 password usually looks like
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_AUTH_FAIL:
        return LinkStatus::bad_credentials;
    default:
        return LinkStatus::offline;
    }
}

} // namespace

LinkObservation EspWifiAdapter::status() const {
    portENTER_CRITICAL(&lock_);
    const LinkObservation observation{wanted_, link_};
    portEXIT_CRITICAL(&lock_);
    return observation;
}

void EspWifiAdapter::cancel() { want(0, {}); }

void EspWifiAdapter::start(Attempt attempt, Credentials credentials) { want(attempt, credentials); }

// From here on events of the old attempt are ignored, because live_ no longer matches.
void EspWifiAdapter::want(Attempt attempt, Credentials credentials) {
    portENTER_CRITICAL(&lock_);
    wanted_ = attempt;
    credentials_ = credentials;
    link_ = attempt ? LinkStatus::connecting : LinkStatus::offline;
    associated_ = false;
    portEXIT_CRITICAL(&lock_);
    if (worker_)
        xTaskNotifyGive(worker_);
}

// Records a final failure found by the worker.
void EspWifiAdapter::settle(Attempt attempt, LinkStatus result) {
    portENTER_CRITICAL(&lock_);
    if (wanted_ == attempt && (link_ == LinkStatus::connecting || link_ == LinkStatus::online))
        link_ = result;
    portEXIT_CRITICAL(&lock_);
}

void EspWifiAdapter::work() {
    portENTER_CRITICAL(&lock_);
    const Attempt wanted = wanted_;
    const Credentials credentials = credentials_;
    const bool online = link_ == LinkStatus::online;
    if (wanted != handled_)
        live_ = 0;
    portEXIT_CRITICAL(&lock_);

    if (wanted == handled_) {
        // A failed attempt is not repeated here; the state machine owns the backoff.
        if (online && !address_and_link_present())
            settle(wanted, LinkStatus::offline);
        return;
    }
    handled_ = wanted;
    if (!tear_down()) {
        // Old events may still arrive, so this attempt must not listen to any.
        settle(wanted, LinkStatus::offline);
        return;
    }
    if (wanted == 0)
        return;

    // tear_down() can take seconds, so look again.
    portENTER_CRITICAL(&lock_);
    const bool current = wanted_ == wanted;
    if (current)
        live_ = wanted;
    portEXIT_CRITICAL(&lock_);
    if (!current)
        return; // want() has left another notification

    const LinkStatus result = connect(credentials);
    if (result != LinkStatus::connecting)
        settle(wanted, result);
}

bool EspWifiAdapter::set_up() {
    if (!netif_) {
        // esp_netif_create_default_wifi_sta() does the same but aborts on failure.
        const esp_netif_config_t config = ESP_NETIF_DEFAULT_WIFI_STA();
        esp_netif_t *netif = esp_netif_new(&config);
        if (!netif)
            return false;
        if (esp_netif_attach_wifi_station(netif) != ESP_OK) {
            esp_netif_destroy_default_wifi(netif);
            return false;
        }
        netif_ = netif;
    }
    if (!driver_ready_) {
        if (esp_wifi_set_default_wifi_sta_handlers() != ESP_OK)
            return false;
        wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
        config.nvs_enable = 0;
        if (esp_wifi_init(&config) != ESP_OK)
            return false;
        driver_ready_ = true;
    }
    const struct {
        esp_event_base_t base;
        std::int32_t id;
    } events[kSubscriptions] = {
        {KUMI_NETWORK_EVENT, kFence},           {WIFI_EVENT, WIFI_EVENT_STA_STOP},
        {WIFI_EVENT, WIFI_EVENT_STA_CONNECTED}, {WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED},
        {IP_EVENT, IP_EVENT_STA_GOT_IP},        {IP_EVENT, IP_EVENT_STA_LOST_IP},
    };
    for (; subscribed_ < kSubscriptions; ++subscribed_) {
        if (esp_event_handler_instance_register(events[subscribed_].base, events[subscribed_].id,
                                                on_event, this, nullptr) != ESP_OK)
            return false;
    }
    return true;
}

// Returns true only when no event of an earlier attempt can be mistaken for a new one.
bool EspWifiAdapter::tear_down() {
    if (!radio_used_)
        return true;
    stop_seen_.store(false);
    if (esp_wifi_stop() != ESP_OK)
        return false;
    wait_until([this] { return stop_seen_.load(); }, kStopEventMs);
    // Lets the default handlers finish with everything the driver posted. The one
    // for STA_STOP stops DHCP, the only source of GOT_IP.
    if (!drain_events())
        return false;
    if (!stop_seen_.load())
        esp_netif_action_stop(netif_, WIFI_EVENT, WIFI_EVENT_STA_STOP, nullptr);
    // DHCP may have posted one more GOT_IP just before it stopped. It is ahead of
    // the next STA_CONNECTED in the queue, so associated_ rejects it.
    radio_used_ = false;
    return true;
}

// The event loop is one FIFO with one task. Once our own event comes out, so has
// every event that was posted before it.
bool EspWifiAdapter::drain_events() {
    const std::uint32_t fence = ++fence_sent_;
    if (esp_event_post(KUMI_NETWORK_EVENT, kFence, &fence, sizeof(fence),
                       pdMS_TO_TICKS(kFencePostMs)) != ESP_OK)
        return false;
    return wait_until([this, fence] { return fence_seen_.load() == fence; }, kFenceMs);
}

// Catches what events miss: esp_netif drops IP events when the loop is full, and
// reports an expired lease only minutes later.
bool EspWifiAdapter::address_and_link_present() const {
    wifi_ap_record_t access_point{};
    esp_netif_ip_info_t address{};
    return esp_wifi_sta_get_ap_info(&access_point) == ESP_OK &&
           esp_netif_get_ip_info(netif_, &address) == ESP_OK && address.ip.addr != 0;
}

LinkStatus EspWifiAdapter::connect(Credentials credentials) {
    wifi_config_t config{};
    if (credentials.ssid.empty() || !fits(credentials.ssid, sizeof(config.sta.ssid)) ||
        !fits(credentials.password, sizeof(config.sta.password)))
        return LinkStatus::bad_credentials;

    // Every attempt, because esp_log_level_set("*", ...) elsewhere undoes it.
    esp_log_level_set("wifi", ESP_LOG_NONE);
    if (esp_log_level_get("wifi") != ESP_LOG_NONE || !set_up())
        return LinkStatus::offline;

    std::copy(credentials.ssid.begin(), credentials.ssid.end(), config.sta.ssid);
    std::copy(credentials.password.begin(), credentials.password.end(), config.sta.password);
    // Never fall back to an open or weaker network that uses the same name.
    config.sta.threshold.authmode =
        credentials.password.empty() ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
    config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;

    if (esp_wifi_set_storage(WIFI_STORAGE_RAM) != ESP_OK ||
        esp_wifi_set_mode(WIFI_MODE_STA) != ESP_OK)
        return LinkStatus::offline;
    esp_err_t error = esp_wifi_set_config(WIFI_IF_STA, &config);
    if (error == ESP_OK) {
        radio_used_ = true;
        error = esp_wifi_start();
    }
    if (error == ESP_OK)
        error = esp_wifi_connect();
    if (error == ESP_ERR_WIFI_SSID || error == ESP_ERR_WIFI_PASSWORD)
        return LinkStatus::bad_credentials;
    return error == ESP_OK ? LinkStatus::connecting : LinkStatus::offline;
}

// Runs in the event loop task. Must not block or call the driver: the driver
// waits for room in this queue, and the worker may be waiting for the driver.
void EspWifiAdapter::on_event(void *self, esp_event_base_t base, std::int32_t id, void *data) {
    static_cast<EspWifiAdapter *>(self)->handle(base, id, data);
}

void EspWifiAdapter::handle(esp_event_base_t base, std::int32_t id, const void *data) {
    if (base == KUMI_NETWORK_EVENT) {
        fence_seen_.store(*static_cast<const std::uint32_t *>(data));
        return;
    }
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_STOP) {
        stop_seen_.store(true);
        return;
    }
    portENTER_CRITICAL(&lock_);
    const bool online = link_ == LinkStatus::online;
    if (live_ != 0 && live_ == wanted_ && (online || link_ == LinkStatus::connecting)) {
        if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
            associated_ = true;
        } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
            const auto reason = static_cast<const wifi_event_sta_disconnected_t *>(data)->reason;
            link_ = online ? LinkStatus::offline : connect_failure(reason);
        } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
            const auto &event = *static_cast<const ip_event_got_ip_t *>(data);
            if (associated_ && event.esp_netif == netif_ && event.ip_info.ip.addr != 0)
                link_ = LinkStatus::online;
        } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP && online) {
            // While connecting this is the timer of an earlier lease; ignore it.
            link_ = LinkStatus::offline;
        }
    }
    portEXIT_CRITICAL(&lock_);
}

} // namespace network
} // namespace kumi
