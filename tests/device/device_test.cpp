#include "../../firmware/components/device/include/device.hpp"

#include <cassert>
#include <cstdint>
#include <cstring>

using namespace kumi::device;

namespace {

// Synthetic values for host tests only. Not device credentials.
constexpr char kMqttPassword[] = "synthetic-mqtt-secret";
constexpr char kWifiPassword[] = "synthetic-wifi-secret";
constexpr char kCaPem[] =
    "-----BEGIN CERTIFICATE-----\nSYNTHETIC-TEST-CA\n-----END CERTIFICATE-----\n";
constexpr char kClientCert[] =
    "-----BEGIN CERTIFICATE-----\nSYNTHETIC-TEST-CERT\n-----END CERTIFICATE-----\n";
constexpr char kClientKey[] = "-----BEGIN KEY-----\nSYNTHETIC-TEST-KEY\n-----END KEY-----\n";
const std::uint8_t kBindkey[kBindkeySize] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
                                             0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xf0, 0x01};

struct FakeClock final : Clock {
    Millis now{0};
    Millis reported{0};
    bool use_reported{false};
    Millis monotonic_ms() const override { return use_reported ? reported : now; }
};

struct FakeWatchdog final : Watchdog {
    FakeClock *clock{nullptr};
    Millis timeout{0};
    Millis last_feed{0};
    unsigned feeds{0};
    bool armed{false};
    bool fail_arm{false};

    bool arm(Millis timeout_ms) override {
        if (fail_arm) {
            armed = false;
            return false;
        }
        timeout = timeout_ms == 0 ? 1 : timeout_ms;
        armed = true;
        last_feed = clock ? clock->now : 0;
        return true;
    }
    void feed() override {
        ++feeds;
        last_feed = clock ? clock->now : 0;
    }
    bool expired() const override {
        if (!armed || !clock)
            return false;
        return saturating_age(clock->now, last_feed) >= timeout;
    }
};

ProvisioningInput valid_input(const char *board, const char *client, BoardTarget target) {
    ProvisioningInput input;
    input.board_id = text_view(board);
    input.mqtt_client_id = text_view(client);
    input.gateway_id = text_view(board);
    input.target = target;
    input.role = BoardRole::receiver;
    input.mqtt_host = text_view("mqtt.example.test");
    input.mqtt_port = kDefaultMqttPort;
    input.mqtt_username = text_view("device-user");
    input.mqtt_password = bytes_view(kMqttPassword);
    input.tls_ca_pem = bytes_view(kCaPem);
    input.tls_client_cert_pem = bytes_view(kClientCert);
    input.tls_client_key_pem = bytes_view(kClientKey);
    input.sensor_bindkey = bytes_view(kBindkey, kBindkeySize);
    input.wifi_ssid = text_view("lab-ssid");
    input.wifi_password = bytes_view(kWifiPassword);
    return input;
}

bool contains_secret(const char *text) {
    return std::strstr(text, kMqttPassword) || std::strstr(text, kWifiPassword) ||
           std::strstr(text, "SYNTHETIC-TEST-CA") || std::strstr(text, "SYNTHETIC-TEST-CERT") ||
           std::strstr(text, "SYNTHETIC-TEST-KEY") || std::strstr(text, "1122334455667788") ||
           std::strstr(text, "lab-ssid") || std::strstr(text, "device-user") ||
           std::strstr(text, "mqtt.example.test");
}

void load_ok(DeviceConfig &config, const ProvisioningInput &input) {
    assert(config.load(input) == ProvisionError::none);
    assert(config.ready());
}

void missing_and_invalid_provisioning() {
    DeviceConfig config;
    ProvisioningInput input = valid_input("board-a", "client-a", BoardTarget::esp32);

    input.mqtt_password = {};
    assert(validate(input) == ProvisionError::missing_mqtt_password);
    assert(config.load(input) == ProvisionError::missing_mqtt_password);
    assert(!config.ready());

    input = valid_input("board-a", "client-a", BoardTarget::esp32);
    input.wifi_password = {};
    assert(config.load(input) == ProvisionError::missing_wifi_password);

    input = valid_input("board-a", "client-a", BoardTarget::esp32);
    input.sensor_bindkey = {};
    assert(config.load(input) == ProvisionError::missing_sensor_bindkey);

    input = valid_input("board-a", "client-a", BoardTarget::esp32);
    const std::uint8_t short_key[4] = {1, 2, 3, 4};
    input.sensor_bindkey = bytes_view(short_key, sizeof(short_key));
    assert(config.load(input) == ProvisionError::invalid_sensor_bindkey);

    const std::uint8_t zero_key[kBindkeySize]{};
    input = valid_input("board-a", "client-a", BoardTarget::esp32);
    input.sensor_bindkey = bytes_view(zero_key, sizeof(zero_key));
    assert(config.load(input) == ProvisionError::invalid_sensor_bindkey);

    input = valid_input("board-a", "client-a", BoardTarget::esp32);
    input.mqtt_client_id = {};
    assert(config.load(input) == ProvisionError::missing_mqtt_client_id);

    input = valid_input("board-a", "client a", BoardTarget::esp32);
    assert(config.load(input) == ProvisionError::invalid_mqtt_client_id);

    input = valid_input("board-a", "client-a", BoardTarget::unset);
    assert(config.load(input) == ProvisionError::missing_target);

    input = valid_input("board-a", "client-a", BoardTarget::esp32);
    input.mqtt_port = 0;
    assert(config.load(input) == ProvisionError::invalid_mqtt_port);

    input = valid_input("board-a", "client-a", BoardTarget::esp32);
    input.mqtt_port = 1883;
    assert(config.load(input) == ProvisionError::invalid_mqtt_port);

    input = valid_input("board-a", "client-a", BoardTarget::esp32);
    input.tls_ca_pem = {};
    assert(config.load(input) == ProvisionError::missing_tls_ca);

    input = valid_input("board-a", "client-a", BoardTarget::esp32);
    input.tls_ca_pem = bytes_view("not-a-pem");
    assert(config.load(input) == ProvisionError::invalid_tls_material);

    input = valid_input("board-a", "client-a", BoardTarget::esp32);
    input.tls_ca_pem = bytes_view("-----END CERTIFICATE-----\njunk\n-----BEGIN CERTIFICATE-----\n");
    assert(config.load(input) == ProvisionError::invalid_tls_material);

    input = valid_input("board-a", "client-a", BoardTarget::esp32);
    input.mqtt_port = 1883;
    input.allow_insecure_mqtt_port = true;
    load_ok(config, input);
    char insecure_summary[kSummaryMax];
    assert(config.format_redacted(insecure_summary, sizeof(insecure_summary)));
    assert(std::strstr(insecure_summary, "insecure_port=true"));

    input = valid_input("board-a", "client-a", BoardTarget::esp32);
    input.tls_ca_pem = {};
    input.use_certificate_bundle = true;
    load_ok(config, input);

    input = valid_input("board-a", "client-a", BoardTarget::esp32);
    input.tls_client_key_pem = {};
    assert(config.load(input) == ProvisionError::incomplete_tls_client_auth);

    input = valid_input("board-a", "client-a", BoardTarget::esp32);
    input.wifi_ssid = {};
    assert(config.load(input) == ProvisionError::missing_wifi_ssid);

    input = valid_input("board-a", "client-a", BoardTarget::esp32);
    input.gateway_id = text_view("bad id");
    assert(config.load(input) == ProvisionError::invalid_gateway_id);

    DeviceConfig empty;
    char summary[kSummaryMax];
    assert(empty.format_redacted(summary, sizeof(summary)));
    assert(std::strcmp(summary, "provisioned=false") == 0);
}

void duplicate_client_ids_are_rejected() {
    DeviceConfig first;
    DeviceConfig second;
    load_ok(first, valid_input("board-a", "shared-client", BoardTarget::esp32));
    load_ok(second, valid_input("board-b", "shared-client", BoardTarget::esp32s3));
    assert(validate_pair(first, second) == ProvisionError::duplicate_mqtt_client_id);

    BoardRegistry registry;
    assert(registry.add(first) == ProvisionError::none);
    assert(registry.add(second) == ProvisionError::duplicate_mqtt_client_id);
    assert(registry.size() == 1);

    DeviceConfig unique;
    load_ok(unique, valid_input("board-b", "client-b", BoardTarget::esp32s3));
    assert(registry.add(unique) == ProvisionError::none);
    assert(registry.size() == 2);
    DeviceConfig moved = static_cast<DeviceConfig &&>(unique);
    assert(registry.at(1) != nullptr);
    assert(std::strcmp(registry.at(1)->mqtt_client_id, "client-b") == 0);
    assert(moved.ready());
}

void stalled_scan_is_independent() {
    DeviceConfig config;
    load_ok(config, valid_input("board-a", "client-a", BoardTarget::esp32));
    FakeClock clock;
    FakeWatchdog watchdog;
    watchdog.clock = &clock;
    HealthPolicy policy;
    policy.scan_stall_ms = 10;
    policy.sensor_stale_ms = 50;
    policy.heartbeat_ms = 5;
    policy.watchdog_timeout_ms = 20;
    DeviceHealth health(config, clock, watchdog, policy);

    health.set_restart_reason(RestartReason::power_on);
    health.set_connectivity(ConnectivityState::online);
    health.start_scanner();
    health.note_scan_activity();
    health.note_valid_sensor();
    health.tick();
    auto snap = health.snapshot();
    assert(snap.scanner == ScannerHealth::scanning);
    assert(snap.sensor == SensorFreshness::fresh);
    assert(snap.connectivity == ConnectivityState::online);

    clock.now = 10;
    health.tick();
    snap = health.snapshot();
    assert(snap.scanner == ScannerHealth::stalled);
    assert(snap.sensor == SensorFreshness::fresh);
    assert(snap.connectivity == ConnectivityState::online);

    health.note_scan_activity();
    health.tick();
    snap = health.snapshot();
    assert(snap.scanner == ScannerHealth::scanning);
}

void scanner_restart_starts_a_new_stall_window() {
    DeviceConfig config;
    load_ok(config, valid_input("board-a", "client-a", BoardTarget::esp32));
    FakeClock clock;
    FakeWatchdog watchdog;
    watchdog.clock = &clock;
    HealthPolicy policy;
    policy.scan_stall_ms = 10;
    policy.watchdog_timeout_ms = 20;
    DeviceHealth health(config, clock, watchdog, policy);

    health.start_scanner();
    health.note_scan_activity();
    health.tick();
    health.stop_scanner();
    clock.now = 1000;
    health.start_scanner();
    health.tick();
    assert(health.snapshot().scanner == ScannerHealth::scanning);
    assert(watchdog.feeds >= 2);
    assert(health.snapshot().watchdog == WatchdogState::ok);
}

void stalled_scan_stops_watchdog_feeds() {
    DeviceConfig config;
    load_ok(config, valid_input("board-a", "client-a", BoardTarget::esp32));
    FakeClock clock;
    FakeWatchdog watchdog;
    watchdog.clock = &clock;
    HealthPolicy policy;
    policy.scan_stall_ms = 10;
    policy.watchdog_timeout_ms = 8;
    DeviceHealth health(config, clock, watchdog, policy);

    health.start_scanner();
    health.note_scan_activity();
    health.tick();
    const unsigned feeds_before_stall = watchdog.feeds;
    assert(feeds_before_stall == 1);

    clock.now = 10;
    health.tick();
    health.tick();
    health.tick();
    assert(health.snapshot().scanner == ScannerHealth::stalled);
    assert(watchdog.feeds == feeds_before_stall);

    clock.now = 18;
    health.tick();
    assert(watchdog.expired());
    assert(health.snapshot().watchdog == WatchdogState::expired);
}

void newer_activity_does_not_underflow_to_stall() {
    DeviceConfig config;
    load_ok(config, valid_input("board-a", "client-a", BoardTarget::esp32));
    FakeClock clock;
    FakeWatchdog watchdog;
    watchdog.clock = &clock;
    HealthPolicy policy;
    policy.scan_stall_ms = 10;
    DeviceHealth health(config, clock, watchdog, policy);

    clock.now = 10;
    health.start_scanner();
    health.note_scan_activity();
    health.tick();

    clock.now = 12;
    health.note_scan_activity();
    clock.use_reported = true;
    clock.reported = 11;
    health.tick();
    assert(health.snapshot().scanner == ScannerHealth::scanning);
    assert(saturating_age(11, 12) == 0);
}

void offline_connectivity_does_not_rewrite_other_health() {
    DeviceConfig config;
    load_ok(config, valid_input("board-s3", "client-s3", BoardTarget::esp32s3));
    FakeClock clock;
    FakeWatchdog watchdog;
    watchdog.clock = &clock;
    HealthPolicy policy;
    policy.scan_stall_ms = 30;
    policy.sensor_stale_ms = 40;
    DeviceHealth health(config, clock, watchdog, policy);

    health.start_scanner();
    health.note_scan_activity();
    health.note_valid_sensor();
    health.set_connectivity(ConnectivityState::online);
    health.tick();

    health.set_connectivity(ConnectivityState::offline);
    health.tick();
    auto snap = health.snapshot();
    assert(snap.connectivity == ConnectivityState::offline);
    assert(snap.scanner == ScannerHealth::scanning);
    assert(snap.sensor == SensorFreshness::fresh);

    health.set_connectivity(ConnectivityState::connecting);
    health.tick();
    snap = health.snapshot();
    assert(snap.connectivity == ConnectivityState::connecting);
    assert(snap.scanner == ScannerHealth::scanning);
}

void sensor_stale_is_not_scanner_or_connectivity() {
    DeviceConfig config;
    load_ok(config, valid_input("board-a", "client-a", BoardTarget::esp32));
    FakeClock clock;
    FakeWatchdog watchdog;
    watchdog.clock = &clock;
    HealthPolicy policy;
    policy.scan_stall_ms = 100;
    policy.sensor_stale_ms = 15;
    DeviceHealth health(config, clock, watchdog, policy);

    health.start_scanner();
    health.set_connectivity(ConnectivityState::online);
    health.note_valid_sensor();
    health.tick();
    assert(health.snapshot().sensor == SensorFreshness::fresh);

    clock.now = 15;
    health.note_scan_activity();
    health.tick();
    auto snap = health.snapshot();
    assert(snap.sensor == SensorFreshness::stale);
    assert(snap.scanner == ScannerHealth::scanning);
    assert(snap.connectivity == ConnectivityState::online);
    assert(watchdog.feeds >= 1);

    health.set_connectivity(ConnectivityState::offline);
    health.tick();
    snap = health.snapshot();
    assert(snap.sensor == SensorFreshness::stale);
    assert(snap.scanner == ScannerHealth::scanning);
    assert(snap.connectivity == ConnectivityState::offline);
}

void watchdog_expires_without_ticks() {
    DeviceConfig config;
    load_ok(config, valid_input("board-a", "client-a", BoardTarget::esp32));
    FakeClock clock;
    FakeWatchdog watchdog;
    watchdog.clock = &clock;
    HealthPolicy policy;
    policy.watchdog_timeout_ms = 8;
    DeviceHealth health(config, clock, watchdog, policy);

    health.tick();
    assert(health.snapshot().watchdog == WatchdogState::ok);
    assert(watchdog.feeds == 1);

    clock.now = 8;
    assert(watchdog.expired());
    assert(health.snapshot().watchdog == WatchdogState::expired);

    health.tick();
    assert(health.snapshot().watchdog == WatchdogState::ok);
    assert(watchdog.feeds == 2);
}

void failed_watchdog_arm_reports_disarmed() {
    DeviceConfig config;
    load_ok(config, valid_input("board-a", "client-a", BoardTarget::esp32));
    FakeClock clock;
    FakeWatchdog watchdog;
    watchdog.clock = &clock;
    watchdog.fail_arm = true;
    DeviceHealth health(config, clock, watchdog);
    health.tick();
    assert(watchdog.feeds == 0);
    assert(health.snapshot().watchdog == WatchdogState::disarmed);
}

void redacted_output_hides_private_values() {
    DeviceConfig config;
    load_ok(config, valid_input("board-a", "client-a", BoardTarget::esp32));
    assert(config.mqtt_password().size == std::strlen(kMqttPassword));
    assert(config.sensor_bindkey().size == kBindkeySize);
    assert(config.tls_ca_pem_cstr()[config.tls_ca_pem().size] == '\0');

    char summary[kSummaryMax];
    char heartbeat[kSummaryMax];
    char health_line[kSummaryMax];
    assert(config.format_redacted(summary, sizeof(summary)));
    assert(!contains_secret(summary));
    assert(std::strstr(summary, "mqtt_password=redacted"));
    assert(std::strstr(summary, "sensor_bindkey=redacted"));
    assert(std::strstr(summary, "wifi_ssid=present"));
    assert(std::strstr(summary, "board-a"));
    assert(std::strstr(summary, "client-a"));

    FakeClock clock;
    FakeWatchdog watchdog;
    watchdog.clock = &clock;
    DeviceHealth health(config, clock, watchdog);
    health.start_scanner();
    health.note_scan_activity();
    health.note_valid_sensor();
    health.set_connectivity(ConnectivityState::online);
    health.set_queue_depth(3);
    health.set_drop_count(1);
    health.set_restart_reason(RestartReason::software);
    health.tick();
    assert(health.format_heartbeat(heartbeat, sizeof(heartbeat)));
    assert(health.format_health(health_line, sizeof(health_line)));
    assert(!std::strstr(heartbeat, kMqttPassword));
    assert(!std::strstr(health_line, kWifiPassword));
    assert(std::strstr(heartbeat, "HEARTBEAT "));
    assert(std::strstr(heartbeat, "scanner=scanning"));
    assert(std::strstr(heartbeat, "sensor=fresh"));
    assert(std::strstr(heartbeat, "connectivity=online"));
    assert(std::strstr(health_line, "HEALTH "));
}

void default_config_has_no_compiled_secrets() {
    DeviceConfig config;
    assert(!config.ready());
    assert(config.mqtt_password().size == 0);
    assert(config.wifi_password().size == 0);
    assert(config.sensor_bindkey().size == 0);
    assert(config.tls_ca_pem().size == 0);
    assert(config.tls_client_key_pem().size == 0);
    assert(config.mqtt_host()[0] == '\0');
    assert(config.identity().mqtt_client_id[0] == '\0');
    static_assert(sizeof(DeviceConfig) <= kDeviceConfigBudget, "DeviceConfig too large");
}

} // namespace

int main() {
    missing_and_invalid_provisioning();
    duplicate_client_ids_are_rejected();
    stalled_scan_is_independent();
    scanner_restart_starts_a_new_stall_window();
    stalled_scan_stops_watchdog_feeds();
    newer_activity_does_not_underflow_to_stall();
    offline_connectivity_does_not_rewrite_other_health();
    sensor_stale_is_not_scanner_or_connectivity();
    watchdog_expires_without_ticks();
    failed_watchdog_arm_reports_disarmed();
    redacted_output_hides_private_values();
    default_config_has_no_compiled_secrets();
}
