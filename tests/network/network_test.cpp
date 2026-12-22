// Runs the real adapters against a scripted ESP-IDF. The worker, the event loop and
// the TCP/IP task are stepped by hand, so every interleaving below is deterministic.
#include "esp_event.h"
#include "esp_netif_sntp.h"
#include "esp_network.hpp"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "esp_log.h"
#include "esp_timer.h"

#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <string>
#include <vector>

using namespace kumi::connectivity;
using kumi::network::EspNetwork;

const esp_event_base_t WIFI_EVENT = "WIFI_EVENT";
const esp_event_base_t IP_EVENT = "IP_EVENT";

namespace {

constexpr std::uint32_t kAddress = 0x0100000A;
constexpr std::int64_t kWallClock = 1800000000;

struct Event {
    esp_event_base_t base;
    std::int32_t id;
    std::vector<std::uint8_t> data;
};
struct Handler {
    esp_event_base_t base;
    std::int32_t id;
    esp_event_handler_t function;
    void *argument;
};
struct WorkerIdle {};
enum class Context { owner, worker, event_loop, tcpip };

struct World {
    Context context = Context::owner;
    int locks_held = 0;
    int notifications = 0;
    void (*worker_function)(void *) = nullptr;
    void *worker_argument = nullptr;
    std::function<void()> on_delay; // once, at the next vTaskDelay()
    std::uint32_t delayed_ms = 0;
    std::int64_t now_us = 5000000;
    std::int64_t wall = 0;
    esp_log_level_t wifi_log = ESP_LOG_INFO;
    bool log_level_stuck = false;
    std::vector<std::string> calls;

    std::deque<Event> events;
    std::vector<Handler> handlers;
    bool loop_exists = false, loop_stuck = false;
    int fail_register_at = -1;

    int netifs_created = 0, fail_netif_init = 0, fail_netif_new = 0, fail_attach = 0;
    esp_netif_t netif;
    bool dhcp_running = false;
    bool lease_races_stop = false; // GOT_IP is posted while DHCP is being stopped
    std::uint32_t address = 0;

    int fail_wifi_init = 0;
    bool driver_ready = false, started = false, associated = false;
    enum { stop_event, no_stop_event } stop_mode = stop_event;
    esp_err_t stop_result = ESP_OK, config_result = ESP_OK, connect_result = ESP_OK;
    int nvs_enable = -1, connects = 0, netif_stops = 0;
    wifi_storage_t storage = WIFI_STORAGE_FLASH;
    wifi_config_t config{};

    bool sntp_allocated = false, sntp_enabled = false;
    bool sntp_stop_queued = false, tcpip_stuck = false;
    int sntp_starts = 0, fail_sntp_init = 0;
    esp_sntp_config_t sntp{};
};
World *world = nullptr;

bool take(int &counter) { return counter > 0 && counter-- > 0; }

struct In {
    explicit In(Context context) : previous(world->context) { world->context = context; }
    ~In() { world->context = previous; }
    Context previous;
};

void worker_call(const char *name) {
    assert(world->context == Context::worker);
    assert(world->locks_held == 0);
    world->calls.push_back(name);
}

template <typename T> void post(esp_event_base_t base, std::int32_t id, const T &data) {
    const auto *bytes = reinterpret_cast<const std::uint8_t *>(&data);
    world->events.push_back({base, id, {bytes, bytes + sizeof(data)}});
}
void post_connected() { post(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, 0); }
void post_disconnected(std::uint8_t reason) {
    wifi_event_sta_disconnected_t event{};
    event.reason = reason;
    post(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, event);
}
void post_got_ip(std::uint32_t address = kAddress) {
    ip_event_got_ip_t event{};
    event.esp_netif = &world->netif;
    event.ip_info.ip.addr = address;
    world->address = address;
    post(IP_EVENT, IP_EVENT_STA_GOT_IP, event);
}
void post_lost_ip() {
    world->address = 0;
    post(IP_EVENT, IP_EVENT_STA_LOST_IP, ip_event_got_ip_t{});
}

void stop_netif() {
    if (world->dhcp_running && world->lease_races_stop)
        post_got_ip();
    world->dhcp_running = false;
    world->address = 0;
}

// One event: first the default Wi-Fi handlers, then the registered ones.
void dispatch_one() {
    In in(Context::event_loop);
    const Event event = world->events.front();
    world->events.pop_front();
    if (event.base == WIFI_EVENT && event.id == WIFI_EVENT_STA_CONNECTED)
        world->dhcp_running = true;
    if (event.base == WIFI_EVENT &&
        (event.id == WIFI_EVENT_STA_STOP || event.id == WIFI_EVENT_STA_DISCONNECTED))
        stop_netif();
    auto data = event.data;
    for (const auto &handler : std::vector<Handler>(world->handlers))
        if (std::strcmp(handler.base, event.base) == 0 && handler.id == event.id)
            handler.function(handler.argument, handler.base, event.id, data.data());
}
void dispatch() {
    while (!world->events.empty())
        dispatch_one();
}

// A reply that reaches the running SNTP client.
void sntp_reply() {
    assert(world->sntp_enabled);
    In in(Context::tcpip);
    world->wall = kWallClock;
    timeval time{kWallClock, 0};
    world->sntp.sync_cb(&time);
}
void run_tcpip() {
    if (world->sntp_stop_queued && !world->tcpip_stuck) {
        world->sntp_enabled = false;
        world->sntp_stop_queued = false;
    }
}

void run_worker() {
    In in(Context::worker);
    try {
        world->worker_function(world->worker_argument);
    } catch (const WorkerIdle &) {
    }
}
void link_check() {
    ++world->notifications; // stands in for the periodic timeout
    run_worker();
}

struct Rig {
    World state;
    EspNetwork network{"time.example.invalid"};
    std::string ssid = "synthetic-ssid", password = "synthetic-password";

    Rig() {
        world = &state;
        assert(network.begin());
    }
    ~Rig() { world = nullptr; }
    Attempt begin() { return network.wifi().begin({ssid, password}); }
    LinkStatus link() { return network.wifi().status().status; }
    Attempt connect() {
        network.wifi().cancel();
        const Attempt attempt = begin();
        run_worker();
        return attempt;
    }
    Attempt go_online() {
        const Attempt attempt = connect();
        associate();
        post_got_ip();
        dispatch();
        assert(link() == LinkStatus::online);
        return attempt;
    }
    void associate() {
        assert(state.started);
        state.associated = true;
        post_connected();
    }
    void cancel() {
        network.wifi().cancel();
        run_worker();
    }
    Attempt sync() {
        network.clock().cancel_sync();
        const Attempt attempt = network.clock().begin_sync();
        run_worker();
        return attempt;
    }
    SyncStatus clock() { return network.clock().sync_status().status; }
    int count(const char *name) const {
        int total = 0;
        for (const auto &call : state.calls)
            total += call == name;
        return total;
    }
    int index(const char *name) const {
        for (std::size_t i = 0; i < state.calls.size(); ++i)
            if (state.calls[i] == name)
                return static_cast<int>(i);
        assert(!"call not made");
        return -1;
    }
};

} // namespace

// FreeRTOS
void portENTER_CRITICAL(portMUX_TYPE *lock) {
    assert(!lock->held);
    lock->held = true;
    ++world->locks_held;
}
void portEXIT_CRITICAL(portMUX_TYPE *lock) {
    assert(lock->held);
    lock->held = false;
    --world->locks_held;
}
TaskHandle_t xTaskCreateStatic(void (*function)(void *), const char *, std::uint32_t,
                               void *argument, UBaseType_t, StackType_t *, StaticTask_t *task) {
    world->worker_function = function;
    world->worker_argument = argument;
    return task;
}
void xTaskNotifyGive(TaskHandle_t) {
    assert(world->locks_held == 0);
    ++world->notifications;
}
std::uint32_t ulTaskNotifyTake(BaseType_t, TickType_t wait) {
    assert(wait > 0 && wait <= 10000); // the periodic link check must not disappear
    if (world->notifications == 0)
        throw WorkerIdle{};
    world->notifications = 0;
    return 1;
}
void vTaskDelay(TickType_t ticks) {
    assert(world->context == Context::worker && ticks > 0);
    world->delayed_ms += ticks;
    assert(world->delayed_ms < 60000); // every wait is bounded
    if (world->on_delay) {
        const auto hook = std::move(world->on_delay);
        world->on_delay = nullptr;
        hook();
    }
    if (!world->loop_stuck && !world->events.empty())
        dispatch_one();
    run_tcpip();
}

// Log, timer, wall clock
void esp_log_level_set(const char *tag, esp_log_level_t level) {
    assert(std::strcmp(tag, "wifi") == 0);
    if (!world->log_level_stuck)
        world->wifi_log = level;
}
esp_log_level_t esp_log_level_get(const char *) { return world->wifi_log; }
std::int64_t esp_timer_get_time() { return world->now_us; }
int fake_gettimeofday(timeval *time, void *) {
    time->tv_sec = static_cast<decltype(time->tv_sec)>(world->wall);
    time->tv_usec = 0;
    return 0;
}

// Events
esp_err_t esp_event_loop_create_default() {
    if (world->loop_exists)
        return ESP_ERR_INVALID_STATE;
    world->loop_exists = true;
    return ESP_OK;
}
esp_err_t esp_event_handler_instance_register(esp_event_base_t base, std::int32_t id,
                                              esp_event_handler_t function, void *argument,
                                              esp_event_handler_instance_t *) {
    worker_call("register");
    if (static_cast<int>(world->handlers.size()) == world->fail_register_at) {
        world->fail_register_at = -1;
        return ESP_ERR_NO_MEM;
    }
    world->handlers.push_back({base, id, function, argument});
    return ESP_OK;
}
esp_err_t esp_event_post(esp_event_base_t base, std::int32_t id, const void *data, std::size_t size,
                         TickType_t wait) {
    worker_call("post");
    assert(wait <= 10000);
    if (world->events.size() >= 32)
        return ESP_ERR_TIMEOUT;
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    world->events.push_back({base, id, {bytes, bytes + size}});
    return ESP_OK;
}

// Network interface
esp_err_t esp_netif_init() { return take(world->fail_netif_init) ? ESP_FAIL : ESP_OK; }
esp_netif_t *esp_netif_new(const esp_netif_config_t *) {
    worker_call("netif_new");
    if (take(world->fail_netif_new))
        return nullptr;
    assert(++world->netifs_created == 1);
    return &world->netif;
}
esp_err_t esp_netif_attach_wifi_station(esp_netif_t *) {
    return take(world->fail_attach) ? ESP_FAIL : ESP_OK;
}
void esp_netif_destroy_default_wifi(void *) { --world->netifs_created; }
void esp_netif_action_stop(void *netif, esp_event_base_t, std::int32_t, void *) {
    worker_call("netif_stop");
    assert(netif == &world->netif);
    ++world->netif_stops;
    stop_netif();
}
esp_err_t esp_netif_get_ip_info(esp_netif_t *, esp_netif_ip_info_t *info) {
    worker_call("get_ip_info");
    *info = {};
    info->ip.addr = world->address;
    return ESP_OK;
}

// Wi-Fi
esp_err_t esp_wifi_set_default_wifi_sta_handlers() { return ESP_OK; }
esp_err_t esp_wifi_init(const wifi_init_config_t *config) {
    worker_call("init");
    assert(world->wifi_log == ESP_LOG_NONE);
    assert(!world->driver_ready);
    if (take(world->fail_wifi_init))
        return ESP_ERR_NO_MEM;
    world->driver_ready = true;
    world->nvs_enable = config->nvs_enable;
    return ESP_OK;
}
esp_err_t esp_wifi_set_storage(wifi_storage_t storage) {
    worker_call("set_storage");
    world->storage = storage;
    return ESP_OK;
}
esp_err_t esp_wifi_set_mode(wifi_mode_t mode) {
    worker_call("set_mode");
    assert(mode == WIFI_MODE_STA);
    return ESP_OK;
}
esp_err_t esp_wifi_set_config(wifi_interface_t, wifi_config_t *config) {
    worker_call("set_config");
    assert(world->wifi_log == ESP_LOG_NONE);
    assert(world->storage == WIFI_STORAGE_RAM && world->nvs_enable == 0);
    world->config = *config;
    return world->config_result;
}
esp_err_t esp_wifi_start() {
    worker_call("start");
    assert(!world->started);
    world->started = true;
    post(WIFI_EVENT, WIFI_EVENT_STA_START, 0);
    return ESP_OK;
}
esp_err_t esp_wifi_connect() {
    worker_call("connect");
    assert(world->started);
    ++world->connects;
    return world->connect_result;
}
esp_err_t esp_wifi_stop() {
    worker_call("stop");
    if (world->stop_result != ESP_OK)
        return world->stop_result;
    if (world->stop_mode == World::stop_event) {
        if (world->associated)
            post_disconnected(WIFI_REASON_ASSOC_LEAVE);
        if (world->started)
            post(WIFI_EVENT, WIFI_EVENT_STA_STOP, 0);
    }
    world->started = world->associated = false;
    return ESP_OK;
}
esp_err_t esp_wifi_sta_get_ap_info(wifi_ap_record_t *) {
    worker_call("get_ap_info");
    return world->associated ? ESP_OK : ESP_ERR_WIFI_NOT_CONNECT;
}

// SNTP
esp_err_t esp_netif_sntp_init(const esp_sntp_config_t *config) {
    worker_call("sntp_init");
    if (take(world->fail_sntp_init))
        return ESP_ERR_NO_MEM;
    assert(!world->sntp_allocated && !world->sntp_enabled);
    assert(config->start && !config->smooth_sync && !config->wait_for_sync);
    world->sntp = *config;
    world->sntp_allocated = world->sntp_enabled = true;
    ++world->sntp_starts;
    return ESP_OK;
}
void esp_netif_sntp_deinit() {
    worker_call("sntp_deinit");
    // Freeing it under a running client is a use-after-free in the real one.
    assert(world->sntp_allocated && !world->sntp_enabled);
    world->sntp_allocated = false;
}
void esp_sntp_stop() {
    worker_call("sntp_stop");
    world->sntp_stop_queued = true;
}
bool esp_sntp_enabled() { return world->sntp_enabled; }

namespace {

void test_start_up() {
    Rig rig;
    void (*const function)(void *) = rig.state.worker_function;
    rig.state.worker_function = nullptr;
    assert(rig.network.begin()); // no second worker
    assert(!rig.state.worker_function);
    rig.state.worker_function = function;

    World other;
    world = &other;
    EspNetwork second{"time.example.invalid"};
    other.fail_netif_init = 1;
    assert(!second.begin());
    other.loop_exists = true; // made by the application
    assert(second.begin());
}

void test_driver_configuration() {
    Rig rig;
    rig.connect();
    const auto &sta = rig.state.config.sta;
    assert(std::memcmp(sta.ssid, "synthetic-ssid\0", 15) == 0);
    assert(std::memcmp(sta.password, "synthetic-password\0", 19) == 0);
    assert(sta.threshold.authmode == WIFI_AUTH_WPA2_PSK);
    assert(rig.index("set_storage") < rig.index("set_config"));
    assert(rig.index("set_config") < rig.index("start"));

    rig.password.clear();
    rig.connect();
    assert(rig.state.config.sta.threshold.authmode == WIFI_AUTH_OPEN);
    assert(rig.state.config.sta.password[0] == 0);
    assert(rig.count("init") == 1);

    rig.ssid.assign(32, 's'); // full arrays have no terminator
    rig.password.assign(64, 'a');
    rig.connect();
    assert(rig.link() == LinkStatus::connecting);
    assert(rig.state.config.sta.ssid[31] == 's' && rig.state.config.sta.password[63] == 'a');
}

void test_no_connection_while_the_driver_could_log_the_ssid() {
    Rig rig;
    rig.connect();
    rig.state.wifi_log = ESP_LOG_INFO; // esp_log_level_set("*", ...) in the application
    rig.connect();
    assert(rig.state.wifi_log == ESP_LOG_NONE);
    rig.state.wifi_log = ESP_LOG_INFO;
    rig.state.log_level_stuck = true;
    const int connects = rig.state.connects;
    rig.connect();
    assert(rig.link() == LinkStatus::offline && rig.state.connects == connects);
}

void test_online_needs_association_and_an_address() {
    Rig rig;
    const Attempt attempt = rig.begin();
    assert(rig.network.wifi().status().attempt == attempt);
    assert(rig.link() == LinkStatus::connecting);
    assert(rig.state.calls.empty()); // the owner never calls the driver
    run_worker();
    post_got_ip();
    dispatch();
    assert(rig.link() == LinkStatus::connecting);
    rig.associate();
    dispatch();
    assert(rig.link() == LinkStatus::connecting);
    post_got_ip(0);
    dispatch();
    assert(rig.link() == LinkStatus::connecting);
    ip_event_got_ip_t other{};
    esp_netif_t other_netif;
    other.esp_netif = &other_netif;
    other.ip_info.ip.addr = kAddress;
    post(IP_EVENT, IP_EVENT_STA_GOT_IP, other);
    dispatch();
    assert(rig.link() == LinkStatus::connecting);
    post_got_ip();
    dispatch();
    assert(rig.link() == LinkStatus::online);
    assert(rig.network.wifi().status().attempt == attempt);

    rig.network.wifi().cancel();
    rig.network.wifi().cancel();
    const auto cancelled = rig.network.wifi().status();
    assert(cancelled.attempt == 0 && cancelled.status == LinkStatus::offline);
    run_worker();
    assert(!rig.state.started);
    run_worker();
    assert(rig.count("stop") == 1);
}

// The events of attempt 1 are still queued when attempt 2 begins.
void test_queued_events_of_an_old_attempt() {
    Rig rig;
    rig.connect();
    rig.associate();
    post_got_ip();
    const Attempt second = rig.connect();
    assert(rig.state.connects == 2);
    assert(rig.link() == LinkStatus::connecting);
    dispatch();
    assert(rig.network.wifi().status().attempt == second);
    assert(rig.link() == LinkStatus::connecting);
    rig.associate();
    post_got_ip();
    dispatch();
    assert(rig.link() == LinkStatus::online);
}

// They come out after the owner began attempt 2, but before the worker noticed.
void test_old_events_before_the_worker_runs() {
    Rig rig;
    rig.connect();
    rig.associate();
    rig.network.wifi().cancel();
    rig.begin();
    post_got_ip();
    dispatch();
    assert(rig.link() == LinkStatus::connecting);
    post_disconnected(WIFI_REASON_AUTH_FAIL);
    dispatch();
    assert(rig.link() == LinkStatus::connecting);
    run_worker();
    dispatch();
    assert(rig.link() == LinkStatus::connecting);
}

// They come out while the worker is stopping the radio for attempt 2.
void test_old_events_during_tear_down() {
    Rig rig;
    rig.connect();
    rig.associate();
    dispatch();
    rig.state.on_delay = [] {
        world->events.push_front({WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, {0}});
        post_got_ip();
    };
    rig.connect();
    dispatch();
    assert(rig.link() == LinkStatus::connecting);
}

// DHCP posts one last GOT_IP while it is being stopped, behind our own marker.
void test_lease_racing_with_the_stop() {
    for (const auto mode : {World::stop_event, World::no_stop_event}) {
        Rig rig;
        rig.connect();
        rig.associate();
        dispatch();
        rig.state.stop_mode = mode;
        rig.state.lease_races_stop = true;
        rig.connect();
        assert(rig.state.connects == 2);
        rig.associate();
        dispatch();
        assert(rig.link() == LinkStatus::connecting);
        assert(rig.state.netif_stops == (mode == World::no_stop_event ? 1 : 0));
    }
}

void test_undrained_event_loop_blocks_the_next_attempt() {
    Rig rig;
    rig.connect();
    rig.connect(); // the marker of this round must not count for the next one
    rig.associate();
    post_got_ip();
    rig.state.loop_stuck = true;
    rig.connect();
    assert(rig.link() == LinkStatus::offline);
    assert(rig.state.connects == 2);
    rig.state.loop_stuck = false;
    dispatch(); // the old events and the late marker
    assert(rig.link() == LinkStatus::offline);
    rig.go_online();
    assert(rig.state.connects == 3);
}

void test_full_event_queue_blocks_the_next_attempt() {
    Rig rig;
    rig.connect();
    for (int i = 0; i < 40; ++i)
        post(WIFI_EVENT, 99, 0);
    rig.state.loop_stuck = true;
    rig.connect();
    assert(rig.link() == LinkStatus::offline && rig.state.connects == 1);
}

void test_failed_stop_blocks_the_next_attempt() {
    Rig rig;
    rig.go_online();
    rig.state.stop_result = ESP_FAIL;
    rig.connect();
    assert(rig.link() == LinkStatus::offline && rig.state.connects == 1);
    post_got_ip();
    dispatch();
    assert(rig.link() == LinkStatus::offline);
    rig.state.stop_result = ESP_OK;
    rig.go_online();
}

void test_newest_attempt_wins() {
    Rig rig;
    rig.go_online();
    Attempt third = 0;
    rig.state.on_delay = [&] {
        In in(Context::owner);
        rig.network.wifi().cancel();
        third = rig.begin();
    };
    rig.network.wifi().cancel();
    rig.begin();
    run_worker();
    assert(third == 3 && rig.state.connects == 2);
    assert(rig.network.wifi().status().attempt == third);
    rig.associate();
    post_got_ip();
    dispatch();
    assert(rig.link() == LinkStatus::online);
}

void test_disconnect_is_not_hidden_by_a_newer_event() {
    Rig rig;
    rig.go_online();
    post_disconnected(WIFI_REASON_BEACON_TIMEOUT);
    post_connected();
    post_got_ip();
    dispatch();
    assert(rig.link() == LinkStatus::offline);
    link_check(); // no reconnect without the state machine
    assert(rig.state.connects == 1);
    rig.go_online();

    post_lost_ip();
    post_got_ip();
    dispatch();
    assert(rig.link() == LinkStatus::offline);
}

void test_old_lease_timer_does_not_fail_an_attempt() {
    Rig rig;
    rig.connect();
    rig.associate();
    post_lost_ip();
    post_got_ip();
    dispatch();
    assert(rig.link() == LinkStatus::online);
}

void test_link_check_replaces_missing_events() {
    Rig rig;
    rig.go_online();
    link_check();
    assert(rig.link() == LinkStatus::online);
    rig.state.address = 0; // lease expired, event minutes away or dropped
    link_check();
    assert(rig.link() == LinkStatus::offline);
    rig.go_online();
    rig.state.associated = false;
    link_check();
    assert(rig.link() == LinkStatus::offline);
}

void test_failure_reasons() {
    const struct {
        std::uint8_t reason;
        LinkStatus expected;
    } cases[] = {{WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT, LinkStatus::bad_credentials},
                 {WIFI_REASON_HANDSHAKE_TIMEOUT, LinkStatus::bad_credentials},
                 {WIFI_REASON_AUTH_FAIL, LinkStatus::bad_credentials},
                 {WIFI_REASON_NO_AP_FOUND, LinkStatus::offline}};
    for (const auto &item : cases) {
        Rig rig;
        rig.connect();
        post_disconnected(item.reason);
        dispatch();
        assert(rig.link() == item.expected);
        rig.go_online(); // the password worked, so a later timeout is not its fault
        post_disconnected(item.reason);
        dispatch();
        assert(rig.link() == LinkStatus::offline);
    }
}

void test_invalid_credentials_never_reach_the_driver() {
    const std::string bad[][2] = {{std::string(33, 's'), "synthetic"},
                                  {"synthetic", std::string(65, 'p')},
                                  {std::string("a\0b", 3), "synthetic"},
                                  {"synthetic", std::string("a\0b", 3)},
                                  {"", "synthetic"}};
    for (const auto &item : bad) {
        Rig rig;
        rig.ssid = item[0];
        rig.password = item[1];
        rig.connect();
        assert(rig.link() == LinkStatus::bad_credentials);
        assert(rig.state.calls.empty());
    }
}

void test_driver_errors_fail_the_attempt() {
    for (const esp_err_t error : {ESP_FAIL, ESP_ERR_WIFI_PASSWORD, ESP_ERR_WIFI_SSID}) {
        for (esp_err_t World::*step : {&World::config_result, &World::connect_result}) {
            Rig rig;
            rig.state.*step = error;
            rig.connect();
            assert(rig.link() ==
                   (error == ESP_FAIL ? LinkStatus::offline : LinkStatus::bad_credentials));
            rig.state.*step = ESP_OK;
            rig.go_online();
        }
    }
}

void test_set_up_is_retried_without_duplicates() {
    Rig rig;
    rig.state.fail_netif_new = rig.state.fail_attach = rig.state.fail_wifi_init = 1;
    rig.state.fail_register_at = 3;
    for (int i = 0; i < 4; ++i) {
        rig.connect();
        assert(rig.link() == LinkStatus::offline);
    }
    rig.go_online();
    assert(rig.state.handlers.size() == 6);
}

void test_clock_sync() {
    Rig rig;
    rig.state.now_us = 5999;
    assert(rig.network.clock().monotonic_ms() == 5);
    const Attempt attempt = rig.network.clock().begin_sync();
    assert(rig.state.calls.empty()); // the owner never calls lwIP
    run_worker();
    assert(std::strcmp(rig.state.sntp.servers[0], "time.example.invalid") == 0);
    assert(rig.clock() == SyncStatus::pending);
    rig.state.now_us = 7000999;
    sntp_reply();
    auto sample = rig.network.clock().sync_status();
    assert(sample.attempt == attempt && sample.status == SyncStatus::ready);
    assert(sample.completed_at_ms == 7000 && sample.unix_seconds == kWallClock);

    rig.state.now_us += 60000000;
    sntp_reply(); // lwIP polls again by itself
    rig.state.wall += 60;
    sample = rig.network.clock().sync_status();
    assert(sample.completed_at_ms == 7000 && sample.unix_seconds == kWallClock + 60);

    rig.network.clock().cancel_sync();
    rig.network.clock().cancel_sync();
    sample = rig.network.clock().sync_status();
    assert(sample.attempt == 0 && sample.status == SyncStatus::pending);
    run_worker();
    assert(!rig.state.sntp_allocated && rig.count("sntp_stop") == 1);
}

void test_late_reply_is_not_credited_to_a_new_sync() {
    Rig rig;
    rig.sync();
    rig.network.clock().cancel_sync();
    rig.network.clock().begin_sync();
    sntp_reply(); // the worker has not noticed yet
    assert(rig.clock() == SyncStatus::pending);
    rig.state.on_delay = sntp_reply; // the worker is stopping the old client
    run_worker();
    assert(rig.clock() == SyncStatus::pending);
    assert(rig.state.sntp_starts == 2);
    sntp_reply();
    assert(rig.clock() == SyncStatus::ready);
}

void test_old_client_must_be_gone_first() {
    Rig rig;
    rig.sync();
    rig.state.tcpip_stuck = true;
    rig.sync();
    assert(rig.clock() == SyncStatus::failed && rig.state.sntp_starts == 1);
    sntp_reply();
    assert(rig.clock() == SyncStatus::failed);
    rig.state.tcpip_stuck = false;
    rig.sync();
    sntp_reply();
    assert(rig.clock() == SyncStatus::ready && rig.state.sntp_starts == 2);
}

void test_newest_sync_wins() {
    Rig rig;
    rig.sync();
    rig.state.on_delay = [&] {
        In in(Context::owner);
        rig.network.clock().cancel_sync();
    };
    rig.sync();
    assert(!rig.state.sntp_enabled && rig.state.sntp_starts == 1);
    assert(rig.network.clock().sync_status().attempt == 0);
}

void test_client_start_failure() {
    Rig rig;
    rig.state.fail_sntp_init = 1;
    rig.sync();
    assert(rig.clock() == SyncStatus::failed);
    rig.sync();
    assert(rig.clock() == SyncStatus::pending && rig.state.sntp_enabled);

    for (const char *server : {static_cast<const char *>(nullptr), ""}) {
        World other;
        world = &other;
        EspNetwork network{server};
        assert(network.begin());
        network.clock().begin_sync();
        run_worker();
        assert(network.clock().sync_status().status == SyncStatus::failed);
        assert(other.sntp_starts == 0);
    }
}

// The real state machine on top of both adapters.
void test_with_connectivity() {
    Rig rig;
    Connectivity connectivity(rig.network.wifi(), rig.network.clock(), {rig.ssid, rig.password});
    const auto step = [&](std::int64_t ms) {
        rig.state.now_us += ms * 1000;
        connectivity.tick();
        run_worker();
    };
    const auto come_up = [&] {
        rig.associate();
        post_got_ip();
        dispatch();
        step(100);
        assert(connectivity.wifi_ready() && !connectivity.clock_ready());
        rig.state.now_us += 50000;
        sntp_reply();
        step(100);
        assert(connectivity.clock_ready());
    };
    step(1);
    come_up();

    // The link drops and returns between two ticks: both must be renewed.
    post_disconnected(WIFI_REASON_BEACON_TIMEOUT);
    post_connected();
    post_got_ip();
    dispatch();
    connectivity.tick();
    assert(!connectivity.wifi_ready() && !connectivity.clock_ready());
    assert(connectivity.link_fault() == LinkFault::disconnected);
    sntp_reply(); // still running until the worker stops it
    run_worker();
    assert(!rig.state.sntp_enabled && !rig.state.started);
    step(1000);
    assert(rig.state.started);
    come_up();
    assert(rig.state.connects == 2 && rig.state.sntp_starts == 2);

    // A wrong password is reported and retried with backoff.
    post_disconnected(WIFI_REASON_BEACON_TIMEOUT);
    dispatch();
    step(1);
    step(1000);
    post_disconnected(WIFI_REASON_AUTH_FAIL);
    dispatch();
    step(1);
    assert(connectivity.link_fault() == LinkFault::bad_credentials);
}

} // namespace

int main() {
    test_start_up();
    test_driver_configuration();
    test_no_connection_while_the_driver_could_log_the_ssid();
    test_online_needs_association_and_an_address();
    test_queued_events_of_an_old_attempt();
    test_old_events_before_the_worker_runs();
    test_old_events_during_tear_down();
    test_lease_racing_with_the_stop();
    test_undrained_event_loop_blocks_the_next_attempt();
    test_full_event_queue_blocks_the_next_attempt();
    test_failed_stop_blocks_the_next_attempt();
    test_newest_attempt_wins();
    test_disconnect_is_not_hidden_by_a_newer_event();
    test_old_lease_timer_does_not_fail_an_attempt();
    test_link_check_replaces_missing_events();
    test_failure_reasons();
    test_invalid_credentials_never_reach_the_driver();
    test_driver_errors_fail_the_attempt();
    test_set_up_is_retried_without_duplicates();
    test_clock_sync();
    test_late_reply_is_not_credited_to_a_new_sync();
    test_old_client_must_be_gone_first();
    test_newest_sync_wins();
    test_client_start_failure();
    test_with_connectivity();
    std::puts("network adapter tests passed");
}
