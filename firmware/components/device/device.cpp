#include "device.hpp"

#include <cstdio>
#include <cstring>

namespace kumi {
namespace device {
namespace {

void wipe(void *ptr, std::size_t size) {
    auto *bytes = static_cast<volatile std::uint8_t *>(ptr);
    while (size--)
        *bytes++ = 0;
}

bool view_empty(TextView view) { return view.data == nullptr || view.size == 0; }

bool view_empty(BytesView view) { return view.data == nullptr || view.size == 0; }

bool copy_text(char *out, std::size_t capacity, TextView view) {
    if (capacity == 0 || view_empty(view) || view.size >= capacity)
        return false;
    for (std::size_t i = 0; i < view.size; ++i) {
        if (view.data[i] == '\0')
            return false;
        out[i] = view.data[i];
    }
    out[view.size] = '\0';
    return true;
}

bool id_charset_ok(TextView view, std::size_t max_len) {
    if (view_empty(view) || view.size > max_len)
        return false;
    for (std::size_t i = 0; i < view.size; ++i) {
        const char c = view.data[i];
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '-';
        if (!ok)
            return false;
    }
    return true;
}

bool host_ok(TextView view) {
    if (view_empty(view) || view.size > kHostMax)
        return false;
    for (std::size_t i = 0; i < view.size; ++i) {
        const unsigned char c = static_cast<unsigned char>(view.data[i]);
        if (c <= 32 || c == 127)
            return false;
    }
    return true;
}

bool all_zero(BytesView view) {
    if (view_empty(view))
        return true;
    for (std::size_t i = 0; i < view.size; ++i) {
        if (view.data[i] != 0)
            return false;
    }
    return true;
}

bool secret_ok(BytesView view, std::size_t max_size) {
    return !view_empty(view) && view.size <= max_size && !all_zero(view);
}

std::size_t find_bytes(BytesView haystack, const char *needle, std::size_t from) {
    const std::size_t n = std::strlen(needle);
    if (view_empty(haystack) || n == 0 || from >= haystack.size || haystack.size - from < n)
        return haystack.size;
    for (std::size_t i = from; i + n <= haystack.size; ++i) {
        if (std::memcmp(haystack.data + i, needle, n) == 0)
            return i;
    }
    return haystack.size;
}

bool pem_shape_ok(BytesView view) {
    if (view_empty(view) || view.size > kPemMax)
        return false;
    std::size_t i = 0;
    while (i < view.size && (view.data[i] == ' ' || view.data[i] == '\t' || view.data[i] == '\r' ||
                             view.data[i] == '\n'))
        ++i;
    const std::size_t begin = find_bytes(view, "-----BEGIN ", i);
    if (begin != i)
        return false;
    const std::size_t end = find_bytes(view, "-----END ", begin + 11);
    return end < view.size;
}

Millis nonzero(Millis value) { return value == 0 ? 1 : value; }

bool append(char *out, std::size_t capacity, int &used, const char *text) {
    if (used < 0 || static_cast<std::size_t>(used) >= capacity)
        return false;
    const int wrote =
        std::snprintf(out + used, capacity - static_cast<std::size_t>(used), "%s", text);
    if (wrote < 0 || static_cast<std::size_t>(wrote) >= capacity - static_cast<std::size_t>(used))
        return false;
    used += wrote;
    return true;
}

bool identity_conflict(const PublicIdentity &left, const PublicIdentity &right,
                       ProvisionError &error) {
    if (std::strcmp(left.mqtt_client_id, right.mqtt_client_id) == 0) {
        error = ProvisionError::duplicate_mqtt_client_id;
        return true;
    }
    if (std::strcmp(left.board_id, right.board_id) == 0) {
        error = ProvisionError::duplicate_board_id;
        return true;
    }
    return false;
}

} // namespace

const char *to_string(BoardTarget value) {
    switch (value) {
    case BoardTarget::esp32:
        return "esp32";
    case BoardTarget::esp32s3:
        return "esp32s3";
    case BoardTarget::unset:
        break;
    }
    return "unset";
}

const char *to_string(BoardRole value) {
    switch (value) {
    case BoardRole::receiver:
        return "receiver";
    case BoardRole::unset:
        break;
    }
    return "unset";
}

const char *to_string(ScannerHealth value) {
    switch (value) {
    case ScannerHealth::stopped:
        return "stopped";
    case ScannerHealth::scanning:
        return "scanning";
    case ScannerHealth::stalled:
        return "stalled";
    case ScannerHealth::unknown:
        break;
    }
    return "unknown";
}

const char *to_string(SensorFreshness value) {
    switch (value) {
    case SensorFreshness::fresh:
        return "fresh";
    case SensorFreshness::stale:
        return "stale";
    case SensorFreshness::unknown:
        break;
    }
    return "unknown";
}

const char *to_string(ConnectivityState value) {
    switch (value) {
    case ConnectivityState::connecting:
        return "connecting";
    case ConnectivityState::online:
        return "online";
    case ConnectivityState::offline:
        break;
    }
    return "offline";
}

const char *to_string(WatchdogState value) {
    switch (value) {
    case WatchdogState::ok:
        return "ok";
    case WatchdogState::expired:
        return "expired";
    case WatchdogState::disarmed:
        break;
    }
    return "disarmed";
}

const char *to_string(RestartReason value) {
    switch (value) {
    case RestartReason::power_on:
        return "power_on";
    case RestartReason::software:
        return "software";
    case RestartReason::watchdog:
        return "watchdog";
    case RestartReason::unknown:
        break;
    }
    return "unknown";
}

const char *to_string(ProvisionError value) {
    switch (value) {
    case ProvisionError::none:
        return "none";
    case ProvisionError::missing_board_id:
        return "missing_board_id";
    case ProvisionError::invalid_board_id:
        return "invalid_board_id";
    case ProvisionError::invalid_gateway_id:
        return "invalid_gateway_id";
    case ProvisionError::missing_mqtt_client_id:
        return "missing_mqtt_client_id";
    case ProvisionError::invalid_mqtt_client_id:
        return "invalid_mqtt_client_id";
    case ProvisionError::missing_target:
        return "missing_target";
    case ProvisionError::missing_role:
        return "missing_role";
    case ProvisionError::missing_mqtt_host:
        return "missing_mqtt_host";
    case ProvisionError::invalid_mqtt_host:
        return "invalid_mqtt_host";
    case ProvisionError::invalid_mqtt_port:
        return "invalid_mqtt_port";
    case ProvisionError::missing_mqtt_username:
        return "missing_mqtt_username";
    case ProvisionError::invalid_mqtt_username:
        return "invalid_mqtt_username";
    case ProvisionError::missing_mqtt_password:
        return "missing_mqtt_password";
    case ProvisionError::incomplete_tls_client_auth:
        return "incomplete_tls_client_auth";
    case ProvisionError::missing_tls_ca:
        return "missing_tls_ca";
    case ProvisionError::invalid_tls_material:
        return "invalid_tls_material";
    case ProvisionError::missing_sensor_bindkey:
        return "missing_sensor_bindkey";
    case ProvisionError::invalid_sensor_bindkey:
        return "invalid_sensor_bindkey";
    case ProvisionError::missing_wifi_ssid:
        return "missing_wifi_ssid";
    case ProvisionError::invalid_wifi_ssid:
        return "invalid_wifi_ssid";
    case ProvisionError::missing_wifi_password:
        return "missing_wifi_password";
    case ProvisionError::duplicate_mqtt_client_id:
        return "duplicate_mqtt_client_id";
    case ProvisionError::duplicate_board_id:
        return "duplicate_board_id";
    case ProvisionError::registry_full:
        return "registry_full";
    }
    return "unknown";
}

TextView text_view(const char *value) {
    if (!value)
        return {};
    return {value, std::strlen(value)};
}

BytesView bytes_view(const char *value) {
    if (!value)
        return {};
    return {reinterpret_cast<const std::uint8_t *>(value), std::strlen(value)};
}

BytesView bytes_view(const std::uint8_t *data, std::size_t size) { return {data, size}; }

Millis saturating_age(Millis now, Millis then) { return now > then ? now - then : 0; }

DeviceConfig::~DeviceConfig() { clear(); }

DeviceConfig::DeviceConfig(DeviceConfig &&other) noexcept {
    *this = static_cast<DeviceConfig &&>(other);
}

DeviceConfig &DeviceConfig::operator=(DeviceConfig &&other) noexcept {
    if (this == &other)
        return *this;
    clear();
    identity_ = other.identity_;
    std::memcpy(mqtt_host_, other.mqtt_host_, sizeof(mqtt_host_));
    std::memcpy(mqtt_username_, other.mqtt_username_, sizeof(mqtt_username_));
    std::memcpy(wifi_ssid_, other.wifi_ssid_, sizeof(wifi_ssid_));
    mqtt_port_ = other.mqtt_port_;
    mqtt_password_ = static_cast<SecretBytes<kPasswordMax> &&>(other.mqtt_password_);
    tls_ca_pem_ = static_cast<SecretBytes<kPemMax> &&>(other.tls_ca_pem_);
    tls_client_cert_pem_ = static_cast<SecretBytes<kPemMax> &&>(other.tls_client_cert_pem_);
    tls_client_key_pem_ = static_cast<SecretBytes<kPemMax> &&>(other.tls_client_key_pem_);
    sensor_bindkey_ = static_cast<SecretBytes<kBindkeySize> &&>(other.sensor_bindkey_);
    wifi_password_ = static_cast<SecretBytes<kPasswordMax> &&>(other.wifi_password_);
    use_certificate_bundle_ = other.use_certificate_bundle_;
    insecure_mqtt_port_ = other.insecure_mqtt_port_;
    ready_ = other.ready_;
    other.clear();
    return *this;
}

void DeviceConfig::clear() {
    wipe(&identity_, sizeof(identity_));
    wipe(mqtt_host_, sizeof(mqtt_host_));
    wipe(mqtt_username_, sizeof(mqtt_username_));
    wipe(wifi_ssid_, sizeof(wifi_ssid_));
    mqtt_port_ = 0;
    mqtt_password_.clear();
    tls_ca_pem_.clear();
    tls_client_cert_pem_.clear();
    tls_client_key_pem_.clear();
    sensor_bindkey_.clear();
    wifi_password_.clear();
    use_certificate_bundle_ = false;
    insecure_mqtt_port_ = false;
    ready_ = false;
}

ProvisionError validate(const ProvisioningInput &input) {
    if (view_empty(input.board_id))
        return ProvisionError::missing_board_id;
    if (!id_charset_ok(input.board_id, kBoardIdMax))
        return ProvisionError::invalid_board_id;
    if (view_empty(input.mqtt_client_id))
        return ProvisionError::missing_mqtt_client_id;
    if (!id_charset_ok(input.mqtt_client_id, kClientIdMax))
        return ProvisionError::invalid_mqtt_client_id;
    if (!view_empty(input.gateway_id) && !id_charset_ok(input.gateway_id, kBoardIdMax))
        return ProvisionError::invalid_gateway_id;
    if (input.target == BoardTarget::unset)
        return ProvisionError::missing_target;
    if (input.role == BoardRole::unset)
        return ProvisionError::missing_role;
    if (view_empty(input.mqtt_host))
        return ProvisionError::missing_mqtt_host;
    if (!host_ok(input.mqtt_host))
        return ProvisionError::invalid_mqtt_host;
    if (input.mqtt_port == 0)
        return ProvisionError::invalid_mqtt_port;
    if (input.mqtt_port != kDefaultMqttPort && !input.allow_insecure_mqtt_port)
        return ProvisionError::invalid_mqtt_port;
    if (view_empty(input.mqtt_username))
        return ProvisionError::missing_mqtt_username;
    if (input.mqtt_username.size > kUserMax)
        return ProvisionError::invalid_mqtt_username;
    if (!secret_ok(input.mqtt_password, kPasswordMax))
        return ProvisionError::missing_mqtt_password;
    const bool have_ca = !view_empty(input.tls_ca_pem);
    if (!have_ca && !input.use_certificate_bundle)
        return ProvisionError::missing_tls_ca;
    if (have_ca && !pem_shape_ok(input.tls_ca_pem))
        return ProvisionError::invalid_tls_material;
    const bool have_cert = !view_empty(input.tls_client_cert_pem);
    const bool have_key = !view_empty(input.tls_client_key_pem);
    if (have_cert != have_key)
        return ProvisionError::incomplete_tls_client_auth;
    if ((have_cert && !pem_shape_ok(input.tls_client_cert_pem)) ||
        (have_key && !pem_shape_ok(input.tls_client_key_pem)))
        return ProvisionError::invalid_tls_material;
    if (view_empty(input.sensor_bindkey))
        return ProvisionError::missing_sensor_bindkey;
    if (input.sensor_bindkey.size != kBindkeySize || all_zero(input.sensor_bindkey))
        return ProvisionError::invalid_sensor_bindkey;
    if (view_empty(input.wifi_ssid))
        return ProvisionError::missing_wifi_ssid;
    if (input.wifi_ssid.size > kSsidMax)
        return ProvisionError::invalid_wifi_ssid;
    if (!secret_ok(input.wifi_password, kPasswordMax))
        return ProvisionError::missing_wifi_password;
    return ProvisionError::none;
}

ProvisionError DeviceConfig::load(const ProvisioningInput &input) {
    clear();
    const ProvisionError error = validate(input);
    if (error != ProvisionError::none)
        return error;
    if (!copy_text(identity_.board_id, sizeof(identity_.board_id), input.board_id) ||
        !copy_text(identity_.mqtt_client_id, sizeof(identity_.mqtt_client_id),
                   input.mqtt_client_id)) {
        clear();
        return ProvisionError::invalid_board_id;
    }
    const TextView gateway = view_empty(input.gateway_id) ? input.board_id : input.gateway_id;
    if (!copy_text(identity_.gateway_id, sizeof(identity_.gateway_id), gateway)) {
        clear();
        return ProvisionError::invalid_gateway_id;
    }
    if (!copy_text(mqtt_host_, sizeof(mqtt_host_), input.mqtt_host)) {
        clear();
        return ProvisionError::invalid_mqtt_host;
    }
    if (!copy_text(mqtt_username_, sizeof(mqtt_username_), input.mqtt_username)) {
        clear();
        return ProvisionError::invalid_mqtt_username;
    }
    if (!copy_text(wifi_ssid_, sizeof(wifi_ssid_), input.wifi_ssid)) {
        clear();
        return ProvisionError::invalid_wifi_ssid;
    }
    identity_.target = input.target;
    identity_.role = input.role;
    mqtt_port_ = input.mqtt_port;
    use_certificate_bundle_ = input.use_certificate_bundle;
    insecure_mqtt_port_ = input.mqtt_port != kDefaultMqttPort;
    if (!mqtt_password_.assign(input.mqtt_password)) {
        clear();
        return ProvisionError::missing_mqtt_password;
    }
    if (!sensor_bindkey_.assign(input.sensor_bindkey)) {
        clear();
        return ProvisionError::invalid_sensor_bindkey;
    }
    if (!wifi_password_.assign(input.wifi_password)) {
        clear();
        return ProvisionError::missing_wifi_password;
    }
    if (!view_empty(input.tls_ca_pem) && !tls_ca_pem_.assign(input.tls_ca_pem)) {
        clear();
        return ProvisionError::invalid_tls_material;
    }
    if (!view_empty(input.tls_client_cert_pem) &&
        (!tls_client_cert_pem_.assign(input.tls_client_cert_pem) ||
         !tls_client_key_pem_.assign(input.tls_client_key_pem))) {
        clear();
        return ProvisionError::incomplete_tls_client_auth;
    }
    ready_ = true;
    return ProvisionError::none;
}

bool DeviceConfig::format_redacted(char *out, std::size_t capacity) const {
    if (!out || capacity == 0)
        return false;
    out[0] = '\0';
    if (!ready_)
        return std::snprintf(out, capacity, "provisioned=false") > 0;
    const int wrote = std::snprintf(
        out, capacity,
        "provisioned=true board_id=%s mqtt_client_id=%s gateway_id=%s target=%s role=%s "
        "mqtt_host=present mqtt_port=%u mqtt_username=present wifi_ssid=present "
        "mqtt_password=redacted wifi_password=redacted sensor_bindkey=redacted tls_ca=%s "
        "tls_client_cert=%s tls_client_key=redacted cert_bundle=%s insecure_port=%s",
        identity_.board_id, identity_.mqtt_client_id, identity_.gateway_id,
        to_string(identity_.target), to_string(identity_.role), static_cast<unsigned>(mqtt_port_),
        tls_ca_pem_.empty() ? "absent" : "present",
        tls_client_cert_pem_.empty() ? "absent" : "present",
        use_certificate_bundle_ ? "present" : "absent", insecure_mqtt_port_ ? "true" : "false");
    return wrote > 0 && static_cast<std::size_t>(wrote) < capacity;
}

ProvisionError validate_pair(const DeviceConfig &left, const DeviceConfig &right) {
    if (!left.ready() || !right.ready())
        return ProvisionError::missing_board_id;
    ProvisionError error = ProvisionError::none;
    if (identity_conflict(left.identity(), right.identity(), error))
        return error;
    return ProvisionError::none;
}

ProvisionError BoardRegistry::add(const DeviceConfig &config) {
    if (!config.ready())
        return ProvisionError::missing_board_id;
    if (size_ >= kMaxBoards)
        return ProvisionError::registry_full;
    for (std::size_t i = 0; i < size_; ++i) {
        ProvisionError error = ProvisionError::none;
        if (identity_conflict(boards_[i], config.identity(), error))
            return error;
    }
    boards_[size_++] = config.identity();
    return ProvisionError::none;
}

const PublicIdentity *BoardRegistry::at(std::size_t index) const {
    return index < size_ ? &boards_[index] : nullptr;
}

DeviceHealth::DeviceHealth(const DeviceConfig &config, Clock &clock, Watchdog &watchdog,
                           HealthPolicy policy)
    : config_(config), clock_(clock), watchdog_(watchdog), policy_(policy) {
    policy_.scan_stall_ms = nonzero(policy_.scan_stall_ms);
    policy_.sensor_stale_ms = nonzero(policy_.sensor_stale_ms);
    policy_.heartbeat_ms = nonzero(policy_.heartbeat_ms);
    policy_.watchdog_timeout_ms = nonzero(policy_.watchdog_timeout_ms);
}

void DeviceHealth::set_restart_reason(RestartReason reason) { restart_ = reason; }

void DeviceHealth::set_connectivity(ConnectivityState state) { connectivity_ = state; }

void DeviceHealth::set_queue_depth(std::uint16_t depth) { queue_depth_ = depth; }

void DeviceHealth::set_drop_count(std::uint32_t drops) { drops_ = drops; }

void DeviceHealth::start_scanner() {
    scanner_started_ = true;
    started_scan_ms_ = clock_.monotonic_ms();
    have_scan_ = false;
    scanner_ = ScannerHealth::scanning;
}

void DeviceHealth::stop_scanner() {
    scanner_started_ = false;
    scanner_ = ScannerHealth::stopped;
}

void DeviceHealth::note_scan_activity() {
    have_scan_ = true;
    last_scan_ms_ = clock_.monotonic_ms();
    if (scanner_started_)
        scanner_ = ScannerHealth::scanning;
}

void DeviceHealth::note_valid_sensor() {
    have_sensor_ = true;
    last_sensor_ms_ = clock_.monotonic_ms();
    sensor_ = SensorFreshness::fresh;
}

void DeviceHealth::refresh(Millis now) {
    if (!scanner_started_) {
        scanner_ =
            scanner_ == ScannerHealth::unknown ? ScannerHealth::unknown : ScannerHealth::stopped;
    } else {
        const Millis origin = have_scan_ ? last_scan_ms_ : started_scan_ms_;
        scanner_ = saturating_age(now, origin) >= policy_.scan_stall_ms ? ScannerHealth::stalled
                                                                        : ScannerHealth::scanning;
    }
    if (!have_sensor_)
        sensor_ = SensorFreshness::unknown;
    else
        sensor_ = saturating_age(now, last_sensor_ms_) >= policy_.sensor_stale_ms
                      ? SensorFreshness::stale
                      : SensorFreshness::fresh;
}

void DeviceHealth::tick() {
    const Millis now = clock_.monotonic_ms();
    if (!watchdog_armed_)
        watchdog_armed_ = watchdog_.arm(policy_.watchdog_timeout_ms);
    refresh(now);
    // Stalled scan is a supervised-work failure. Stop feeding so TWDT can recover.
    if (watchdog_armed_ && scanner_ != ScannerHealth::stalled)
        watchdog_.feed();
    if (!have_heartbeat_ || saturating_age(now, last_heartbeat_ms_) >= policy_.heartbeat_ms) {
        last_heartbeat_ms_ = now;
        have_heartbeat_ = true;
    }
}

HealthSnapshot DeviceHealth::snapshot() const {
    HealthSnapshot snap;
    snap.identity = config_.identity();
    snap.scanner = scanner_;
    snap.sensor = sensor_;
    snap.connectivity = connectivity_;
    snap.watchdog = !watchdog_armed_
                        ? WatchdogState::disarmed
                        : (watchdog_.expired() ? WatchdogState::expired : WatchdogState::ok);
    snap.restart = restart_;
    snap.queue_depth = queue_depth_;
    snap.drops = drops_;
    snap.have_scan = have_scan_;
    snap.have_sensor = have_sensor_;
    snap.last_scan_ms = last_scan_ms_;
    snap.last_sensor_ms = last_sensor_ms_;
    snap.now_ms = clock_.monotonic_ms();
    return snap;
}

bool DeviceHealth::heartbeat_due() const {
    if (!have_heartbeat_)
        return true;
    return saturating_age(clock_.monotonic_ms(), last_heartbeat_ms_) >= policy_.heartbeat_ms;
}

bool format_snapshot(const HealthSnapshot &snapshot, char *out, std::size_t capacity) {
    if (!out || capacity == 0)
        return false;
    const Millis scan_age =
        snapshot.have_scan ? saturating_age(snapshot.now_ms, snapshot.last_scan_ms) : 0;
    const Millis sensor_age =
        snapshot.have_sensor ? saturating_age(snapshot.now_ms, snapshot.last_sensor_ms) : 0;
    const int wrote = std::snprintf(
        out, capacity,
        "board_id=%s mqtt_client_id=%s gateway_id=%s target=%s role=%s scanner=%s sensor=%s "
        "connectivity=%s watchdog=%s restart=%s queue_depth=%u drops=%u last_scan_age_ms=%s%llu "
        "last_sensor_age_ms=%s%llu",
        snapshot.identity.board_id, snapshot.identity.mqtt_client_id, snapshot.identity.gateway_id,
        to_string(snapshot.identity.target), to_string(snapshot.identity.role),
        to_string(snapshot.scanner), to_string(snapshot.sensor), to_string(snapshot.connectivity),
        to_string(snapshot.watchdog), to_string(snapshot.restart),
        static_cast<unsigned>(snapshot.queue_depth), static_cast<unsigned>(snapshot.drops),
        snapshot.have_scan ? "" : "none/", static_cast<unsigned long long>(scan_age),
        snapshot.have_sensor ? "" : "none/", static_cast<unsigned long long>(sensor_age));
    return wrote > 0 && static_cast<std::size_t>(wrote) < capacity;
}

bool DeviceHealth::format_heartbeat(char *out, std::size_t capacity) const {
    if (!out || capacity < 12)
        return false;
    int used = 0;
    if (!append(out, capacity, used, "HEARTBEAT "))
        return false;
    if (!format_snapshot(snapshot(), out + used, capacity - static_cast<std::size_t>(used)))
        return false;
    used = static_cast<int>(std::strlen(out));
    return append(out, capacity, used,
                  config_.insecure_mqtt_port() ? " insecure_port=true" : " insecure_port=false");
}

bool DeviceHealth::format_health(char *out, std::size_t capacity) const {
    if (!out || capacity < 9)
        return false;
    int used = 0;
    if (!append(out, capacity, used, "HEALTH "))
        return false;
    return format_snapshot(snapshot(), out + used, capacity - static_cast<std::size_t>(used));
}

} // namespace device
} // namespace kumi
