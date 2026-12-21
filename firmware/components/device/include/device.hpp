#pragma once

#include <cstddef>
#include <cstdint>

namespace kumi {
namespace device {

using Millis = std::uint64_t;

constexpr std::size_t kBoardIdMax = 32;
constexpr std::size_t kClientIdMax = 48;
constexpr std::size_t kHostMax = 128;
constexpr std::size_t kUserMax = 64;
constexpr std::size_t kSsidMax = 32;
constexpr std::size_t kPasswordMax = 64;
constexpr std::size_t kBindkeySize = 16;
constexpr std::size_t kPemMax = 2048;
constexpr std::size_t kMaxBoards = 4;
constexpr std::size_t kSummaryMax = 384;
constexpr std::uint16_t kDefaultMqttPort = 8883;

enum class BoardTarget : std::uint8_t { unset = 0, esp32, esp32s3 };
enum class BoardRole : std::uint8_t { unset = 0, receiver };
enum class ScannerHealth : std::uint8_t { unknown = 0, stopped, scanning, stalled };
enum class SensorFreshness : std::uint8_t { unknown = 0, fresh, stale };
enum class ConnectivityState : std::uint8_t { offline = 0, connecting, online };
enum class WatchdogState : std::uint8_t { disarmed = 0, ok, expired };
enum class RestartReason : std::uint8_t { unknown = 0, power_on, software, watchdog };

enum class ProvisionError : std::uint8_t {
    none = 0,
    missing_board_id,
    invalid_board_id,
    missing_mqtt_client_id,
    invalid_mqtt_client_id,
    missing_target,
    missing_role,
    missing_mqtt_host,
    invalid_mqtt_host,
    invalid_mqtt_port,
    missing_mqtt_username,
    missing_mqtt_password,
    incomplete_tls_client_auth,
    invalid_tls_material,
    missing_sensor_bindkey,
    invalid_sensor_bindkey,
    missing_wifi_ssid,
    missing_wifi_password,
    duplicate_mqtt_client_id,
    duplicate_board_id,
    registry_full,
};

struct TextView {
    const char *data;
    std::size_t size;
};

struct BytesView {
    const std::uint8_t *data;
    std::size_t size;
};

// Caller-owned views. Empty private fields are rejected; nothing is compiled in.
struct ProvisioningInput {
    TextView board_id{};
    TextView mqtt_client_id{};
    TextView gateway_id{};
    BoardTarget target{BoardTarget::unset};
    BoardRole role{BoardRole::unset};
    TextView mqtt_host{};
    std::uint16_t mqtt_port{kDefaultMqttPort};
    TextView mqtt_username{};
    BytesView mqtt_password{};
    BytesView tls_ca_pem{};
    BytesView tls_client_cert_pem{};
    BytesView tls_client_key_pem{};
    BytesView sensor_bindkey{};
    TextView wifi_ssid{};
    BytesView wifi_password{};
};

const char *to_string(BoardTarget value);
const char *to_string(BoardRole value);
const char *to_string(ScannerHealth value);
const char *to_string(SensorFreshness value);
const char *to_string(ConnectivityState value);
const char *to_string(WatchdogState value);
const char *to_string(RestartReason value);
const char *to_string(ProvisionError value);

TextView text_view(const char *value);
BytesView bytes_view(const char *value);
BytesView bytes_view(const std::uint8_t *data, std::size_t size);

class Clock {
  public:
    virtual ~Clock() = default;
    virtual Millis monotonic_ms() const = 0;
};

class Watchdog {
  public:
    virtual ~Watchdog() = default;
    virtual void arm(Millis timeout_ms) = 0;
    virtual void feed() = 0;
    virtual bool expired() const = 0;
};

// Bounded secret storage. Copies wipe on destruction and never format themselves.
class SecretBytes {
  public:
    SecretBytes() = default;
    ~SecretBytes();
    SecretBytes(const SecretBytes &) = delete;
    SecretBytes &operator=(const SecretBytes &) = delete;
    SecretBytes(SecretBytes &&other) noexcept;
    SecretBytes &operator=(SecretBytes &&other) noexcept;

    bool assign(BytesView value, std::size_t max_size);
    void clear();
    bool empty() const { return size_ == 0; }
    std::size_t size() const { return size_; }
    BytesView view() const { return {data_, size_}; }
    bool equals(BytesView value) const;

  private:
    std::uint8_t data_[kPemMax]{};
    std::size_t size_{0};
};

struct PublicIdentity {
    char board_id[kBoardIdMax + 1]{};
    char mqtt_client_id[kClientIdMax + 1]{};
    char gateway_id[kBoardIdMax + 1]{};
    BoardTarget target{BoardTarget::unset};
    BoardRole role{BoardRole::unset};
};

class DeviceConfig {
  public:
    DeviceConfig() = default;
    ~DeviceConfig();
    DeviceConfig(const DeviceConfig &) = delete;
    DeviceConfig &operator=(const DeviceConfig &) = delete;
    DeviceConfig(DeviceConfig &&other) noexcept;
    DeviceConfig &operator=(DeviceConfig &&other) noexcept;

    ProvisionError load(const ProvisioningInput &input);
    void clear();
    bool ready() const { return ready_; }
    const PublicIdentity &identity() const { return identity_; }
    const char *mqtt_host() const { return mqtt_host_; }
    std::uint16_t mqtt_port() const { return mqtt_port_; }
    const char *mqtt_username() const { return mqtt_username_; }
    const char *wifi_ssid() const { return wifi_ssid_; }
    BytesView mqtt_password() const { return mqtt_password_.view(); }
    BytesView tls_ca_pem() const { return tls_ca_pem_.view(); }
    BytesView tls_client_cert_pem() const { return tls_client_cert_pem_.view(); }
    BytesView tls_client_key_pem() const { return tls_client_key_pem_.view(); }
    BytesView sensor_bindkey() const { return sensor_bindkey_.view(); }
    BytesView wifi_password() const { return wifi_password_.view(); }
    bool format_redacted(char *out, std::size_t capacity) const;

  private:
    PublicIdentity identity_{};
    char mqtt_host_[kHostMax + 1]{};
    char mqtt_username_[kUserMax + 1]{};
    char wifi_ssid_[kSsidMax + 1]{};
    std::uint16_t mqtt_port_{0};
    SecretBytes mqtt_password_{};
    SecretBytes tls_ca_pem_{};
    SecretBytes tls_client_cert_pem_{};
    SecretBytes tls_client_key_pem_{};
    SecretBytes sensor_bindkey_{};
    SecretBytes wifi_password_{};
    bool ready_{false};
};

ProvisionError validate(const ProvisioningInput &input);
ProvisionError validate_pair(const DeviceConfig &left, const DeviceConfig &right);

class BoardRegistry {
  public:
    ProvisionError add(const DeviceConfig &config);
    std::size_t size() const { return size_; }
    const DeviceConfig *at(std::size_t index) const;

  private:
    const DeviceConfig *boards_[kMaxBoards]{};
    std::size_t size_{0};
};

struct HealthPolicy {
    Millis scan_stall_ms{15000};
    Millis sensor_stale_ms{120000};
    Millis heartbeat_ms{5000};
    Millis watchdog_timeout_ms{10000};
};

struct HealthSnapshot {
    PublicIdentity identity{};
    ScannerHealth scanner{ScannerHealth::unknown};
    SensorFreshness sensor{SensorFreshness::unknown};
    ConnectivityState connectivity{ConnectivityState::offline};
    WatchdogState watchdog{WatchdogState::disarmed};
    RestartReason restart{RestartReason::unknown};
    std::uint16_t queue_depth{0};
    std::uint32_t drops{0};
    bool have_scan{false};
    bool have_sensor{false};
    Millis last_scan_ms{0};
    Millis last_sensor_ms{0};
    Millis now_ms{0};
};

class DeviceHealth {
  public:
    DeviceHealth(const DeviceConfig &config, Clock &clock, Watchdog &watchdog,
                 HealthPolicy policy = {});
    DeviceHealth(const DeviceHealth &) = delete;
    DeviceHealth &operator=(const DeviceHealth &) = delete;

    void set_restart_reason(RestartReason reason);
    void set_connectivity(ConnectivityState state);
    void set_queue_depth(std::uint16_t depth);
    void set_drop_count(std::uint32_t drops);
    void start_scanner();
    void stop_scanner();
    void note_scan_activity();
    void note_valid_sensor();
    void tick();
    HealthSnapshot snapshot() const;
    bool heartbeat_due() const;
    bool format_heartbeat(char *out, std::size_t capacity) const;
    bool format_health(char *out, std::size_t capacity) const;

  private:
    void refresh(Millis now);
    const DeviceConfig &config_;
    Clock &clock_;
    Watchdog &watchdog_;
    HealthPolicy policy_;
    ScannerHealth scanner_{ScannerHealth::unknown};
    SensorFreshness sensor_{SensorFreshness::unknown};
    ConnectivityState connectivity_{ConnectivityState::offline};
    RestartReason restart_{RestartReason::unknown};
    std::uint16_t queue_depth_{0};
    std::uint32_t drops_{0};
    bool scanner_started_{false};
    bool have_scan_{false};
    bool have_sensor_{false};
    bool watchdog_armed_{false};
    Millis started_scan_ms_{0};
    Millis last_scan_ms_{0};
    Millis last_sensor_ms_{0};
    Millis last_heartbeat_ms_{0};
    bool have_heartbeat_{false};
};

bool format_snapshot(const HealthSnapshot &snapshot, char *out, std::size_t capacity);

} // namespace device
} // namespace kumi
